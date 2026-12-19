module;
#include <rstd/macro.hpp>
module licache;
import rstd;

using namespace rstd::prelude;
using namespace rstd::literals;

namespace fs = rstd::fs;
using ::alloc::collections::DefaultHashEqual;
using rstd::alloc::ArcAllocator;
using rstd::alloc::SharedAllocator;
using rstd::bytes::Bytes;
using rstd::bytes::BytesMut;
using rstd::path::PathBuf;
using rstd::string::SmallStr;
using rstd::sync::Arc;
using rstd::sync::Weak;
using rstd::sync::atomic::Atomic;
using rstd::sync::atomic::Ordering;

template<class T>
using CacheVector = Vec<T, ArcAllocator>;
template<class K, class V>
using CacheMap =
    rstd::collections::HashMap<K, V, rstd::hash::RandomState, DefaultHashEqual<K>, ArcAllocator>;

namespace licache
{
enum class WriteState
{
    Active,
    Aborted,
    Discarded
};

namespace disk_format
{
inline constexpr auto initial_checksum = u64(14695981039346656037ULL);

auto checksum_bytes(u64 value, slice<u8> bytes) -> u64 {
    for (auto byte : bytes)
        value = (value ^ u64(byte.to_primitive())).wrapping_mul(u64(1099511628211ULL));
    return value;
}

struct Record {
    SmallStr key;
    Bytes    variant;
    Bytes    metadata;
    u64      body;
    u64      length;
    u64      checksum;
};

constexpr auto magic = "licache-1"_str;

auto corrupt() -> Error {
    return Error { ErrorCode::CacheMiss };
}

auto region(slice<u8> bytes, usize start, usize length) -> slice<u8> {
    return bytes.subslice(start, length);
}

struct Writer {
    BytesMut bytes;
    bool     failed {};

    void append(slice<u8> value) {
        if (failed) return;
        if (bytes.try_reserve(value.len()).is_err()) {
            failed = true;
            return;
        }
        bytes.put_slice(value);
    }

    template<class Integer>
    void number(Integer value) {
        auto encoded = value.to_le_bytes();
        append(encoded.as_slice());
    }

    void field(slice<u8> value) {
        number(u64(value.len().to_primitive()));
        append(value);
    }
};

struct Reader {
    slice<u8> remaining;

    auto take(usize size) -> Result<slice<u8>> {
        if (size > remaining.len()) return Err(corrupt());
        auto field = region(remaining, usize(), size);
        remaining  = region(remaining, size, remaining.len() - size);
        return Ok(field);
    }

    template<class Integer>
    auto number() -> Result<Integer> {
        auto                             field = rstd_try(take(usize(sizeof(Integer))));
        rstd::array<u8, sizeof(Integer)> encoded {};
        for (usize i; i < field.len(); ++i) encoded[i] = field[i];
        return Ok(Integer::from_le_bytes(encoded));
    }

    auto field() -> Result<slice<u8>> {
        auto size = rstd_try(number<u64>());
        if (size > u64(remaining.len().to_primitive())) return Err(corrupt());
        return take(usize(size.to_primitive()));
    }

    auto text() -> Result<ref<str>> {
        auto bytes = rstd_try(field());
        return rstd::str_::from_utf8(bytes).map_err([](auto) {
            return corrupt();
        });
    }
};

auto encode(const Record& record, const ArcAllocator& allocator) -> Result<Bytes> {
    Writer writer { BytesMut::make_in(allocator.clone()) };
    writer.append(magic.as_bytes());
    writer.number(record.body);
    writer.number(record.length);
    writer.number(record.checksum);
    writer.field(record.key.as_str().as_bytes());
    writer.field(record.variant.as_slice());
    writer.field(record.metadata.as_slice());
    writer.number(checksum_bytes(initial_checksum, writer.bytes.as_slice()));
    if (writer.failed) return Err(Error { ErrorCode::Capacity });
    return Ok(rstd::move(writer.bytes).freeze());
}

auto decode(slice<u8> bytes, const ArcAllocator& allocator) -> Result<Record> {
    constexpr auto footer_size = usize(sizeof(u64));
    if (bytes.len() < magic.as_bytes().len() + footer_size) return Err(corrupt());
    auto   size = bytes.len() - footer_size;
    Reader reader { region(bytes, usize(), size) };
    Reader footer { region(bytes, size, footer_size) };
    auto   checksum = rstd_try(footer.number<u64>());
    if (checksum != checksum_bytes(initial_checksum, reader.remaining)) return Err(corrupt());
    auto header = rstd_try(reader.take(magic.as_bytes().len()));
    if (header != magic.as_bytes()) return Err(corrupt());

    auto body          = rstd_try(reader.number<u64>());
    auto length        = rstd_try(reader.number<u64>());
    auto body_checksum = rstd_try(reader.number<u64>());
    auto key           = rstd_try(reader.text());
    auto variant       = rstd_try(reader.field());
    auto metadata      = rstd_try(reader.field());
    if (! reader.remaining.is_empty()) return Err(corrupt());
    return Ok(Record { SmallStr::make_in(key, allocator.clone()),
                       Bytes::copy_from_slice_in(variant, allocator.clone()),
                       Bytes::copy_from_slice_in(metadata, allocator.clone()),
                       body,
                       length,
                       body_checksum });
}
} // namespace disk_format

namespace
{
constexpr auto block_size = usize(64 * 1024);

auto disk_error(ref<str> operation, rstd::io::Error cause) -> Error {
    return { ErrorCode::Io, operation, Some(rstd::move(cause)) };
}

auto collect_errors(Vec<Error> errors) -> Result<empty> {
    if (! errors.is_empty()) return Err(rstd::move(errors[usize()]));
    return Ok(empty {});
}

auto timestamp(rstd::time::SystemTime time = rstd::time::SystemTime::now()) -> u64 {
    const auto value = time.as_unix_time();
    if (value.seconds < i64()) return u64();
    auto seconds = u64(value.seconds.to_primitive());
    return seconds.saturating_mul(u64(1000000000))
        .saturating_add(u64(value.nanoseconds.to_primitive()));
}
struct RegularFile {
    fs::File file;
    u64      length;
    u64      modified;
};

auto same_identity(const fs::Metadata& a, const fs::Metadata& b) -> bool {
    return a.ino() != u64() && a.ino() == b.ino() && a.dev() == b.dev();
}

struct CacheDirectory {
    fs::Dir         dir;
    Option<PathBuf> root;

    auto check_root() const -> Result<empty> {
        if (! root) return Err(Error { ErrorCode::Unsupported, "cache directory has no path"_str });
        auto actual =
            rstd_try(dir.self_metadata(), disk_error("stat cache directory"_str, rstd::move(_e)));
        auto named = rstd_try(fs::symlink_metadata(root->as_path()),
                              disk_error("stat cache path"_str, rstd::move(_e)));
        if (! named.is_dir() || ! same_identity(actual, named))
            return Err(
                Error { ErrorCode::InvalidOptions, "cache path does not match directory"_str });
        return Ok(empty {});
    }

    auto open(const PathBuf& filename, fs::OpenOptions options) const
        -> rstd::io::Result<fs::File> {
        return dir.open_file_with(filename.as_path(), options.nofollow(true).nonblock(true));
    }
    auto erase(const PathBuf& filename) const -> Result<empty> {
        auto removed = dir.remove_file(filename.as_path());
        if (removed.is_err() &&
            removed.as_ref().unwrap_err().kind().code != rstd::io::ErrorKind::NotFound)
            return Err(disk_error("remove"_str, rstd::move(removed).unwrap_err()));
        return Ok(empty {});
    }
    auto create(const PathBuf& filename, bool readable = false) const
        -> rstd::io::Result<fs::File> {
        return open(
            filename,
            fs::File::options().read(readable).write(true).create_new(true).mode(u32(0600)));
    }
    auto rename(const PathBuf& source, const PathBuf& target) const -> rstd::io::Result<empty> {
        return dir.rename(source.as_path(), dir, target.as_path());
    }
    auto read_regular(const PathBuf& filename, usize maximum) const -> Result<RegularFile> {
        auto file = rstd_try(open(filename, fs::File::options().read(true)),
                             disk_error("open file"_str, rstd::move(_e)));
        auto info = rstd_try(file.metadata(), disk_error("stat open file"_str, rstd::move(_e)));
        if (! info.is_file() || info.len() > u64(maximum.to_primitive()))
            return Err(Error { ErrorCode::CacheMiss });
        auto modified = info.modified();
        return Ok(
            RegularFile { rstd::move(file), info.len(), modified ? timestamp(*modified) : u64() });
    }
    template<class F>
    auto enumerate(F visit) const -> Result<empty> {
        auto files = rstd_try(dir.entries(), disk_error("enumerate entries"_str, rstd::move(_e)));
        while (auto file = files.next()) {
            auto item =
                rstd_try(rstd::move(*file), disk_error("enumerate entry"_str, rstd::move(_e)));
            if (auto name = item.file_name().to_str()) rstd_try(visit(*name));
        }
        return Ok(empty {});
    }
};

auto file_number(ref<str> name, ref<str> prefix) -> Option<u64> {
    auto suffix = name.strip_prefix(prefix);
    if (! suffix) return None();
    auto number = rstd::from_str<u64>(*suffix).ok();
    if (! number || *number == u64() || *number == u64::MAX ||
        rstd::format("{}", *number).as_str() != *suffix)
        return None();
    return number;
}

auto capacity_failure(const Error& error) -> bool {
    return error.code == ErrorCode::Capacity || error.code == ErrorCode::TooLarge;
}

struct Entry {
    disk_format::Record value;
    u64                 sidecar_bytes;
    u64                 revision {};
    u64                 last_use {};
    bool                verified {};
    Arc<empty>          pins;
};

struct Pending {
    SmallStr                       key;
    Bytes                          variant;
    u64                            generation;
    Option<u64>                    replacing;
    fs::File                       file;
    Arc<Atomic<WriteState>>        state;
    u64                            length {};
    u64                            checksum { disk_format::initial_checksum };
    bool                           external {};
    Option<rstd::time::SystemTime> sealed;
};

struct Retired {
    ref<str>    prefix;
    u64         file;
    u64         length;
    Weak<empty> pins;
};

struct DiskIndex {
    CacheDirectory                       directory;
    Options                              options;
    Option<fs::FileLock>                 lock;
    ArcAllocator                         allocator;
    CacheMap<u64, Entry>                 entries;
    CacheMap<SmallStr, CacheVector<u64>> groups;
    CacheMap<u64, Pending>               pending;
    CacheVector<Retired>                 retired;
    u64 total {}, clock {}, latest_invalidation {}, latest_clear {}, latest_shrink {},
        next_id { 1 };
    bool closed {};

    DiskIndex(CacheDirectory       directory,
              Options              options,
              Option<fs::FileLock> lock,
              ArcAllocator         allocator)
        : directory(rstd::move(directory)),
          options(options),
          lock(rstd::move(lock)),
          allocator(rstd::move(allocator)),
          entries(decltype(entries)::make_in(this->allocator.clone())),
          groups(decltype(groups)::make_in(this->allocator.clone())),
          pending(decltype(pending)::make_in(this->allocator.clone())),
          retired(this->allocator.clone()) {}

    auto path(ref<str> kind, u64 id) const -> PathBuf {
        return PathBuf::from(rstd::format("{}{}", kind, id).as_str());
    }

    auto ids(const SmallStr& key) const -> CacheVector<u64> {
        if (auto group = groups.get(key)) return (*group)->clone();
        return CacheVector<u64>::make_in(allocator.clone());
    }

    void insert(u64 id, Entry entry) {
        if (! groups.get(entry.value.key))
            groups.insert(entry.value.key.clone(), CacheVector<u64>::make_in(allocator.clone()));
        auto group = groups.get_mut(entry.value.key);
        (*group)->push(u64(id));
        entries.insert(id, rstd::move(entry));
    }

    auto clean_retired() -> Result<empty> {
        Vec<Error> errors;
        for (usize index; index < retired.len();) {
            const auto& file = retired[index];
            if (! file.pins.expired()) {
                ++index;
                continue;
            }
            auto removed = directory.erase(path(file.prefix, file.file));
            if (removed.is_err()) {
                errors.push(rstd::move(removed).unwrap_err());
                ++index;
                continue;
            }
            total -= file.length;
            (void)retired.remove(index);
        }
        return collect_errors(rstd::move(errors));
    }

    auto remove_counted_file(ref<str> prefix, u64 id, u64 length) -> Result<empty> {
        auto removed = directory.erase(path(prefix, id));
        if (removed.is_err())
            retired.push({ prefix, id, length, Weak<empty>::make() });
        else
            total -= length;
        return removed;
    }

    auto remove(u64 id) -> Result<empty> {
        if (! entries.get(id)) return Ok(empty {});
        rstd_try(directory.erase(path("entry-"_str, id)));
        auto old   = entries.remove(id).unwrap();
        auto group = groups.get_mut(old.value.key);
        for (usize index; index < (*group)->len(); ++index) {
            if ((**group)[index] != id) continue;
            (void)(*group)->remove(index);
            break;
        }
        if ((*group)->is_empty()) (void)groups.remove(old.value.key);
        total -= old.sidecar_bytes;
        if (old.pins.strong_count() == usize(1))
            return remove_counted_file("body-"_str, old.value.body, old.value.length);
        retired.push({ "body-"_str, old.value.body, old.value.length, old.pins.downgrade() });
        return Ok(empty {});
    }

    auto drop_pending(u64 id, ref<str> prefix = "part-"_str) -> Result<empty> {
        auto item = pending.remove(id);
        if (! item) return Ok(empty {});
        const auto length = item->length;
        item              = None();
        auto removed      = remove_counted_file(prefix, id, length);
        if (closed && pending.is_empty()) lock = None();
        return removed;
    }

    auto discard_pending(u64 id) -> Result<empty> {
        auto        state = WriteState::Active;
        const auto& item  = **pending.get(id);
        item.state->compare_exchange_strong(
            state, WriteState::Discarded, Ordering::AcqRel, Ordering::Acquire);
        // An external producer may still be opening or writing this path.
        if (item.external) return Ok(empty {});
        return drop_pending(id);
    }

    auto clean_pending() -> Result<empty> {
        Vec<u64> stale;
        auto     items = pending.iter();
        while (auto item = items.next()) {
            auto [id, entry] = *item;
            if (entry->state->load(Ordering::Acquire) == WriteState::Aborted) stale.push(u64(*id));
        }
        Vec<Error> errors;
        for (auto id : stale) {
            auto removed = drop_pending(id);
            if (removed.is_err()) errors.push(rstd::move(removed).unwrap_err());
        }
        return collect_errors(rstd::move(errors));
    }

    u64 next_prune {};

    auto expired(u64 used, u64 now) const -> bool {
        return options.max_idle_seconds != u64() && now >= used &&
               (now - used) / u64(1000000000) >= options.max_idle_seconds;
    }

    auto prune() -> Result<empty> {
        if (options.max_idle_seconds == u64()) return Ok(empty {});
        auto now = timestamp();
        if (now < next_prune) return Ok(empty {});
        CacheVector<u64> victims(allocator.clone());
        auto             items = entries.iter();
        while (auto item = items.next()) {
            auto [id, entry] = *item;
            if (expired(entry->last_use, now)) victims.push(u64(*id));
        }
        for (auto id : victims) rstd_try(remove(id));
        next_prune =
            now.saturating_add(rstd::cmp::min(u64(60), options.max_idle_seconds) * u64(1000000000));
        return Ok(empty {});
    }

    auto make_room(u64 extra, ref<str> protected_key = ""_str) -> Result<empty> {
        (void)clean_retired();
        if (extra > u64(options.max_bytes.to_primitive()))
            return Err(Error { ErrorCode::TooLarge });
        const auto target = u64(options.max_bytes.to_primitive()) - extra;
        if (total <= target) return Ok(empty {});

        struct Victim {
            u64 id;
            u64 last_use;
        };
        auto older = [](const Victim& a, const Victim& b) {
            return a.last_use < b.last_use || (a.last_use == b.last_use && a.id < b.id);
        };
        auto eligible = [&](const Entry& entry) {
            return entry.value.key.as_str() != protected_key &&
                   entry.pins.strong_count() == usize(1);
        };
        Victim first {};
        auto   items = entries.iter();
        while (auto item = items.next()) {
            auto [id, entry] = *item;
            Victim candidate { *id, entry->last_use };
            if (eligible(*entry) && (first.id == u64() || older(candidate, first)))
                first = candidate;
        }
        if (first.id == u64()) return Err(Error { ErrorCode::Capacity });
        rstd_try(remove(first.id));
        if (total <= target) return Ok(empty {});

        // A large quota reduction needs one ordered pass over the remaining victims.
        CacheVector<Victim> victims(allocator.clone());
        items = entries.iter();
        while (auto item = items.next()) {
            auto [id, entry] = *item;
            if (eligible(*entry)) victims.push({ *id, entry->last_use });
        }
        rstd::slice_::sort_unstable_by(victims.deref_mut(), older);
        for (auto victim : victims) {
            rstd_try(remove(victim.id));
            if (total <= target) return Ok(empty {});
        }
        return Err(Error { ErrorCode::Capacity });
    }

    auto usage() const -> Usage {
        u64  incoming, obsolete;
        auto items = pending.values();
        while (auto item = items.next()) incoming += (*item)->length;
        for (const auto& file : retired) obsolete += file.length;
        return { options.max_bytes, total - incoming - obsolete, incoming, obsolete };
    }

    auto
    start_pending(SmallStr key, Bytes variant, u64 generation, Option<u64> replacing, u64 maximum)
        -> Result<u64> {
        (void)clean_pending();
        (void)prune();
        if (next_id == u64::MAX) return Err(Error { ErrorCode::Capacity });
        const bool external = maximum != u64();
        if (external) rstd_try(make_room(maximum, key.as_str()));
        auto id    = next_id++;
        auto file  = rstd_try(directory.create(path("part-"_str, id), external),
                              disk_error("create body"_str, rstd::move(_e)));
        auto token = Arc<Atomic<WriteState>>::make_in(allocator.clone(), WriteState::Active);
        pending.insert(id,
                       Pending { .key        = rstd::move(key),
                                 .variant    = rstd::move(variant),
                                 .generation = generation,
                                 .replacing  = replacing,
                                 .file       = rstd::move(file),
                                 .state      = rstd::move(token),
                                 .length     = maximum,
                                 .external   = external });
        total += maximum;
        return Ok(id);
    }

    auto inspect_file(u64 id, const Pending& item) const -> Result<fs::Metadata> {
        rstd_try(directory.check_root());
        const auto name  = path("part-"_str, id);
        auto       named = rstd_try(directory.dir.symlink_metadata(name.as_path()),
                                    disk_error("stat prepared path"_str, rstd::move(_e)));
        auto       actual =
            rstd_try(item.file.metadata(), disk_error("stat prepared file"_str, rstd::move(_e)));
        if (! named.is_file() || ! same_identity(named, actual) || actual.nlink() != u64(1))
            return Err(Error { ErrorCode::CacheMiss, "prepared file replaced"_str });
        if (actual.len() > item.length) return Err(Error { ErrorCode::TooLarge });
        if (item.sealed && (item.length != actual.len() || actual.modified().ok() != item.sealed))
            return Err(Error { ErrorCode::CacheMiss, "prepared file changed"_str });
        return Ok(rstd::move(actual));
    }

    auto reserve_pending(u64 id, u64 extra) -> Result<bool> {
        const auto& item    = **pending.get(id);
        const auto  maximum = u64(options.max_bytes.to_primitive());
        auto        room    = item.length > maximum || extra > maximum - item.length
                                  ? Err(Error { ErrorCode::TooLarge })
                                  : make_room(extra, item.key.as_str());
        if (room.is_ok()) return Ok(true);
        auto error = rstd::move(room).unwrap_err();
        if (! capacity_failure(error) || item.generation >= latest_shrink)
            return Err(rstd::move(error));
        rstd_try(discard_pending(id));
        return Ok(false);
    }

    auto clear() -> Result<empty> {
        latest_clear = latest_invalidation = ++clock;
        Vec<Error> errors;
        Vec<u64>   ids;
        auto       writes = pending.keys();
        while (auto id = writes.next()) ids.push(u64(**id));
        auto reclaimed = clean_retired();
        if (reclaimed.is_err()) errors.push(rstd::move(reclaimed).unwrap_err());
        for (auto id : ids) {
            auto discarded = discard_pending(id);
            if (discarded.is_err()) errors.push(rstd::move(discarded).unwrap_err());
        }
        ids.clear();
        auto stored = entries.keys();
        while (auto id = stored.next()) ids.push(u64(**id));
        for (auto id : ids) {
            auto removed = remove(id);
            if (removed.is_err()) errors.push(rstd::move(removed).unwrap_err());
        }
        return collect_errors(rstd::move(errors));
    }

    auto set_maximum(usize bytes) -> Result<empty> {
        auto old          = options.max_bytes;
        options.max_bytes = bytes;
        if (bytes == usize()) return clear();
        auto maximum = u64(bytes.to_primitive());
        if (bytes > old && total <= maximum) return Ok(empty {});
        if (bytes < old) latest_shrink = ++clock;

        Vec<Error> errors;
        auto       reclaimed = clean_retired();
        if (reclaimed.is_err()) errors.push(rstd::move(reclaimed).unwrap_err());
        auto canceled = clean_pending();
        if (canceled.is_err()) errors.push(rstd::move(canceled).unwrap_err());
        if (total > maximum) {
            Vec<u64> writes;
            auto     items = pending.iter();
            while (auto item = items.next()) {
                auto [id, entry] = *item;
                if (entry->length > maximum) writes.push(u64(*id));
            }
            for (auto id : writes) {
                auto discarded = discard_pending(id);
                if (discarded.is_err()) errors.push(rstd::move(discarded).unwrap_err());
            }
            auto trimmed = make_room(u64());
            if (trimmed.is_err() && trimmed.as_ref().unwrap_err().code == ErrorCode::Capacity) {
                writes.clear();
                items = pending.iter();
                while (auto item = items.next()) {
                    auto [id, entry] = *item;
                    if (entry->length != u64()) writes.push(u64(*id));
                }
                for (auto id : writes) {
                    if (total <= maximum) break;
                    auto discarded = discard_pending(id);
                    if (discarded.is_err()) errors.push(rstd::move(discarded).unwrap_err());
                }
            } else if (trimmed.is_err()) {
                errors.push(rstd::move(trimmed).unwrap_err());
            }
        }
        return collect_errors(rstd::move(errors));
    }

    auto publish_sidecar(u64 id, const Bytes& data) -> Result<empty> {
        auto stage       = path("stage-"_str, id);
        auto destination = path("entry-"_str, id);
        auto file =
            rstd_try(directory.create(stage), disk_error("create metadata"_str, rstd::move(_e)));
        auto result = [&]() -> Result<empty> {
            rstd_try(file.write_all(data.as_slice()),
                     disk_error("write metadata"_str, rstd::move(_e)));
            rstd_try(file.sync_all(), disk_error("sync metadata"_str, rstd::move(_e)));
            return directory.rename(stage, destination).map_err([](auto error) {
                return disk_error("publish metadata"_str, rstd::move(error));
            });
        }();
        if (result.is_err()) {
            auto info   = file.metadata();
            auto length = info.is_ok() ? info->len() : u64(data.len().to_primitive());
            total += length;
            (void)remove_counted_file("stage-"_str, id, length);
        }
        return result;
    }

    auto read_file(u64 id, u64 length) const -> Result<RegularFile> {
        auto file = rstd_try(directory.read_regular(path("body-"_str, id), usize::MAX));
        if (file.length != length) return Err(Error { ErrorCode::CacheMiss });
        return Ok(rstd::move(file));
    }

    auto restore(u64 id, const PathBuf& sidecar) -> Result<empty> {
        auto            file = rstd_try(directory.read_regular(sidecar, options.max_metadata));
        CacheVector<u8> raw(allocator.clone());
        rstd_try(rstd::io::read_to_end_limited(file.file, raw, options.max_metadata),
                 disk_error("read metadata"_str, rstd::move(_e)));
        auto       value         = rstd_try(disk_format::decode(raw.as_slice(), allocator));
        const auto sidecar_bytes = u64(raw.len().to_primitive());
        auto       weight        = value.length.checked_add(sidecar_bytes);
        if (value.body != id || ! weight || *weight > u64(options.max_bytes.to_primitive()) ||
            value.key.is_empty())
            return Err(Error { ErrorCode::CacheMiss });
        auto body     = rstd_try(read_file(value.body, value.length));
        auto now      = timestamp();
        auto last_use = rstd::cmp::min(now, rstd::cmp::max(body.modified, file.modified));
        if (last_use == u64()) last_use = now;
        if (expired(last_use, now)) return Err(Error { ErrorCode::CacheMiss });
        for (auto match : ids(value.key)) {
            const auto& other = **entries.get(match);
            if (other.value.variant.as_slice() != value.variant.as_slice()) continue;
            if (id < match) return Err(Error { ErrorCode::CacheMiss });
            rstd_try(remove(match));
        }
        auto used = total.checked_add(*weight);
        if (! used) return Err(Error { ErrorCode::Capacity });
        total = *used;
        insert(id,
               Entry { rstd::move(value),
                       sidecar_bytes,
                       {},
                       last_use,
                       false,
                       Arc<empty>::make_in(allocator.clone()) });
        return Ok(empty {});
    }

    auto recover() -> Result<empty> {
        CacheVector<u64> bodies(allocator.clone());
        rstd_try(directory.enumerate([&](ref<str> name) -> Result<empty> {
            if (auto id = file_number(name, "entry-"_str)) {
                next_id           = rstd::cmp::max(next_id, *id + u64(1));
                const auto file   = PathBuf::from(name);
                auto       result = restore(*id, file);
                if (result.is_err()) rstd_try(directory.erase(file));
            } else if (auto id = file_number(name, "body-"_str)) {
                next_id = rstd::cmp::max(next_id, *id + u64(1));
                bodies.push(u64(*id));
            } else if (auto id = file_number(name, "part-"_str)) {
                // A producer may have outlived its original cache owner.
                next_id = rstd::cmp::max(next_id, *id + u64(1));
                rstd_try(directory.erase(PathBuf::from(name)));
            } else if (file_number(name, "stage-"_str)) {
                rstd_try(directory.erase(PathBuf::from(name)));
            }
            return Ok(empty {});
        }));
        for (auto id : bodies)
            if (! entries.get(id)) rstd_try(directory.erase(path("body-"_str, id)));
        clock = next_id;
        rstd_try(prune());
        return make_room(u64());
    }
};
} // namespace

struct DatabaseState {
    ArcAllocator                 allocator;
    rstd::sync::Mutex<DiskIndex> index;
    Atomic<bool>                 closing { false };
    explicit DatabaseState(DiskIndex index)
        : allocator(index.allocator.clone()), index(rstd::move(index)) {}
};

namespace
{
auto read_block(const fs::File& file, u64 offset, usize length, const ArcAllocator& allocator)
    -> Result<CacheVector<u8>> {
    auto buffer = rstd_try(CacheVector<u8>::try_with_capacity_in(length, allocator.clone()),
                           Err(Error { ErrorCode::Capacity }));
    buffer.resize(length, u8());
    rstd_try(file.read_exact_at(buffer.deref_mut(), offset),
             disk_error("read body"_str, rstd::move(_e)));
    return Ok(rstd::move(buffer));
}

auto body_checksum(const fs::File& file, u64 size, const Stop& stop, const ArcAllocator& allocator)
    -> Result<u64> {
    auto checksum = disk_format::initial_checksum;
    for (u64 offset; offset < size;) {
        if (stop.is_canceled()) return Err(Error { ErrorCode::Canceled });
        auto length = rstd::cmp::min(size - offset, u64(block_size.to_primitive()));
        auto bytes  = rstd_try(read_block(file, offset, usize(length.to_primitive()), allocator));
        checksum    = disk_format::checksum_bytes(checksum, bytes.as_slice());
        offset += length;
    }
    return Ok(checksum);
}
} // namespace

namespace
{
auto cache_available(const DatabaseState& cache) -> Result<empty> {
    if (cache.closing.load(Ordering::Acquire)) return Err(Error { ErrorCode::Closed });
    return Ok(empty {});
}

auto cache_available(const DatabaseState& cache, const Stop& stop) -> Result<empty> {
    if (stop.is_canceled()) return Err(Error { ErrorCode::Canceled });
    return cache_available(cache);
}

auto seal_prepared(const DatabaseState& cache, u64 id, bool collect, const Stop& stop)
    -> Result<Bytes> {
    fs::File     file;
    fs::Metadata initial;
    {
        auto index = cache.index.lock().unwrap();
        rstd_try(cache_available(cache, stop));
        auto pending = index->pending.get(id);
        if (! pending) return Err(Error { ErrorCode::Closed });
        const auto& item = **pending;
        if (! collect && item.sealed) return Ok(Bytes {});
        initial = rstd_try(index->inspect_file(id, item));
        file =
            rstd_try(item.file.try_clone(), disk_error("open prepared body"_str, rstd::move(_e)));
    }

    auto modified =
        rstd_try(initial.modified(), disk_error("stat prepared time"_str, rstd::move(_e)));
    Bytes bytes;
    u64   checksum;
    if (collect) {
        auto buffer =
            rstd_try(read_block(file, u64(), usize(initial.len().to_primitive()), cache.allocator));
        bytes    = Bytes::from_vec(rstd::move(buffer));
        checksum = disk_format::checksum_bytes(disk_format::initial_checksum, bytes.as_slice());
    } else {
        checksum = rstd_try(body_checksum(file, initial.len(), stop, cache.allocator));
    }

    auto index = cache.index.lock().unwrap();
    rstd_try(cache_available(cache, stop));
    auto pending = index->pending.get_mut(id);
    if (! pending) return Err(Error { ErrorCode::Closed });
    auto& item    = **pending;
    auto  current = rstd_try(index->inspect_file(id, item));
    if (current.len() != initial.len() || current.modified().ok() != Some(modified) ||
        (item.sealed && item.checksum != checksum))
        return Err(Error { ErrorCode::CacheMiss, "prepared file changed"_str });
    index->total -= item.length - current.len();
    item.length   = current.len();
    item.checksum = checksum;
    item.sealed   = Some(modified);
    return Ok(rstd::move(bytes));
}

auto write_pending(const DatabaseState&      cache,
                   u64                       id,
                   const Atomic<WriteState>& state,
                   const Bytes&              bytes,
                   const Stop&               stop) -> Result<empty> {
    auto index = cache.index.lock().unwrap();
    rstd_try(cache_available(cache, stop));
    if (state.load(Ordering::Acquire) == WriteState::Discarded) return Ok(empty {});
    (void)index->clean_pending();
    auto pending = index->pending.get_mut(id);
    if (! pending) return Err(Error { ErrorCode::Closed });
    auto&      item   = **pending;
    const auto length = u64(bytes.len().to_primitive());
    if (! rstd_try(index->reserve_pending(id, length))) return Ok(empty {});
    auto written = item.file.write_all(bytes.as_slice());
    if (written.is_err()) {
        // A failed write may have advanced the file. Discard it instead of retrying a chunk.
        if (auto info = item.file.metadata(); info.is_ok()) {
            index->total = index->total - item.length + info->len();
            item.length  = info->len();
        }
        (void)index->drop_pending(id);
        return Err(disk_error("write body"_str, rstd::move(written).unwrap_err()));
    }
    item.length += length;
    item.checksum = disk_format::checksum_bytes(item.checksum, bytes.as_slice());
    index->total += length;
    return Ok(empty {});
}

auto commit_pending(const DatabaseState&      cache,
                    u64                       id,
                    const Atomic<WriteState>& state,
                    Bytes                     metadata,
                    const Stop&               stop) -> Result<CommitResult> {
    auto index = cache.index.lock().unwrap();
    rstd_try(cache_available(cache, stop));
    if (state.load(Ordering::Acquire) == WriteState::Discarded) return Ok(CommitResult::Conflict);
    auto pending = index->pending.get_mut(id);
    if (! pending) return Err(Error { ErrorCode::Closed });
    auto& item = **pending;
    if (state.load(Ordering::Acquire) == WriteState::Aborted)
        return Err(Error { ErrorCode::Canceled });
    if (item.generation < index->latest_invalidation) return Ok(CommitResult::Conflict);
    Option<u64> previous;
    for (auto match : index->ids(item.key)) {
        const auto& entry = **index->entries.get(match);
        if (entry.value.variant.as_slice() != item.variant.as_slice()) continue;
        if (entry.revision > item.generation) return Ok(CommitResult::Conflict);
        previous = Some(match);
    }
    if (item.replacing && item.replacing != previous) return Ok(CommitResult::Conflict);
    auto record =
        disk_format::Record { item.key.clone(), item.variant.clone(), rstd::move(metadata), id,
                              item.length,      item.checksum };
    auto data = rstd_try(disk_format::encode(record, index->allocator));
    if (data.len() > index->options.max_metadata) return Err(Error { ErrorCode::TooLarge });
    if (! rstd_try(index->reserve_pending(id, u64(data.len().to_primitive()))))
        return Ok(CommitResult::Conflict);
    rstd_try(item.file.sync_all(), disk_error("sync body"_str, rstd::move(_e)));
    if (state.load(Ordering::Acquire) == WriteState::Aborted)
        return Err(Error { ErrorCode::Canceled });
    rstd_try(cache_available(cache, stop));
    if (item.external) rstd_try(index->inspect_file(id, item));
    auto source      = index->path("part-"_str, id);
    auto destination = index->path("body-"_str, id);
    rstd_try(index->directory.rename(source, destination),
             disk_error("publish body"_str, rstd::move(_e)));
    auto published = index->publish_sidecar(id, data);
    if (published.is_err()) {
        (void)index->drop_pending(id, "body-"_str);
        return Err(rstd::move(published).unwrap_err());
    }
    const auto sidecar_bytes = u64(data.len().to_primitive());
    index->total += sidecar_bytes;
    if (previous) {
        auto removed = index->remove(*previous);
        if (removed.is_err()) {
            (void)index->remove_counted_file("entry-"_str, id, sidecar_bytes);
            (void)index->drop_pending(id, "body-"_str);
            return Err(rstd::move(removed).unwrap_err());
        }
    }
    (void)index->pending.remove(id);
    auto revision = ++index->clock;
    index->insert(id,
                  Entry { rstd::move(record),
                          sidecar_bytes,
                          revision,
                          timestamp(),
                          true,
                          Arc<empty>::make_in(index->allocator.clone()) });
    return Ok(CommitResult::Published);
}
} // namespace

Snapshot::Snapshot(u64          id,
                   Bytes        variant,
                   Bytes        metadata,
                   u64          length,
                   fs::File     file,
                   Arc<empty>   pins,
                   ArcAllocator allocator)
    : id(id),
      variant(rstd::move(variant)),
      metadata(rstd::move(metadata)),
      length(length),
      file_(rstd::move(file)),
      pins_(rstd::move(pins)),
      allocator_(rstd::move(allocator)) {
}

auto Snapshot::read(u64 offset, usize count) const -> Result<Bytes> {
    if (offset > length || u64(count.to_primitive()) > length - offset)
        return Err(Error { ErrorCode::CacheMiss });
    auto bytes = rstd_try(read_block(file_, offset, count, allocator_));
    return Ok(Bytes::from_vec(rstd::move(bytes)));
}

auto Snapshot::read_all() const -> Result<Bytes> {
    return read(u64(), usize(length.to_primitive()));
}

Writer::Writer(Arc<DatabaseState> cache, Arc<Atomic<WriteState>> state, u64 id)
    : cache_(rstd::move(cache)), state_(rstd::move(state)), id_(id) {
}
Writer::Writer(Writer&&) noexcept = default;
Writer::~Writer() {
    if (state_) request_abort();
}
auto Writer::discarded() const -> bool {
    return state_->load(Ordering::Acquire) == WriteState::Discarded;
}
auto Writer::write(const Bytes& bytes, Stop stop) const -> Result<empty> {
    return write_pending(*cache_, id_, *state_, bytes, stop);
}
auto Writer::commit(Bytes metadata, Stop stop) const -> Result<CommitResult> {
    auto result = commit_pending(*cache_, id_, *state_, rstd::move(metadata), stop);
    if (result.is_err() || *result == CommitResult::Conflict) (void)abort();
    return result;
}
void Writer::request_abort() const {
    state_->store(WriteState::Aborted, Ordering::Release);
}
auto Writer::abort() const -> Result<empty> {
    request_abort();
    auto index = cache_->index.lock().unwrap();
    return index->drop_pending(id_);
}

PreparedFile::PreparedFile(Writer writer, PathBuf path)
    : writer_(Some(rstd::move(writer))), path_(rstd::move(path)) {
}
PreparedFile::PreparedFile(PreparedFile&& other) noexcept
    : writer_(other.writer_.take()), path_(rstd::move(other.path_)) {
}
PreparedFile::~PreparedFile() {
    (void)abort();
}
auto PreparedFile::read_all(Stop stop) const -> Result<Bytes> {
    if (! writer_) return Err(Error { ErrorCode::Closed });
    return seal_prepared(*writer_->cache_, writer_->id_, true, stop);
}
auto PreparedFile::commit(Bytes metadata, Stop stop) -> Result<CommitResult> {
    auto writer = writer_.take();
    if (! writer) return Err(Error { ErrorCode::Closed });
    if (! writer->discarded()) {
        auto sealed = seal_prepared(*writer->cache_, writer->id_, false, stop);
        if (! sealed) {
            (void)writer->abort();
            return Err(rstd::move(sealed).unwrap_err());
        }
    }
    return writer->commit(rstd::move(metadata), stop);
}
auto PreparedFile::abort() -> Result<empty> {
    auto writer = writer_.take();
    if (! writer) return Ok(empty {});
    return writer->abort();
}

Database::Database(Arc<DatabaseState> state): state_(rstd::move(state)) {
}
Database::Database(Database&&) noexcept                    = default;
auto Database::operator=(Database&&) noexcept -> Database& = default;
Database::~Database()                                      = default;

auto open_disk_index(CacheDirectory directory, Options options, SharedAllocator allocator)
    -> Result<Arc<DatabaseState>> {
    if (options.max_metadata == usize())
        return Err(Error { ErrorCode::InvalidOptions, "invalid disk cache capacity"_str });
    auto file = rstd_try(
        directory.open(PathBuf::from("lock"_str),
                       fs::File::options().read(true).write(true).create(true).mode(u32(0600))),
        disk_error("open directory lock"_str, rstd::move(_e)));
    auto locked = rstd_try(fs::FileLock::try_acquire(rstd::move(file), fs::FileLockMode::Exclusive),
                           disk_error("lock directory"_str, rstd::move(_e)));
    if (! locked) return Err(Error { ErrorCode::Busy });
    ArcAllocator owner;
    if (allocator.as_ref() != ::alloc::allocator_ref(::alloc::GLOBAL)) {
        auto control = rstd_try(Arc<empty>::try_make_in(rstd::move(allocator)),
                                Err(Error { ErrorCode::Capacity }));
        owner        = control.allocator_owner();
    }
    DiskIndex index(rstd::move(directory), options, rstd::move(locked), owner.clone());
    rstd_try(index.recover());
    return Ok(Arc<DatabaseState>::make_in(rstd::move(owner), rstd::move(index)));
}

auto Database::open(fs::Dir directory, Options options) -> Result<Database> {
    return open_in(rstd::move(directory), {}, options);
}
auto Database::open(PathBuf directory, Options options) -> Result<Database> {
    return open_in(rstd::move(directory), {}, options);
}
auto Database::open_in(fs::Dir directory, SharedAllocator allocator, Options options)
    -> Result<Database> {
    auto state =
        rstd_try(open_disk_index({ rstd::move(directory) }, options, rstd::move(allocator)));
    return Ok(Database(rstd::move(state)));
}
auto Database::open_in(PathBuf directory, SharedAllocator allocator, Options options)
    -> Result<Database> {
    rstd_try(fs::create_dir_all(directory.as_path()),
             disk_error("create directory"_str, rstd::move(_e)));
    auto root      = rstd_try(fs::Dir::open(directory.as_path()),
                              disk_error("open directory"_str, rstd::move(_e)));
    auto canonical = fs::canonicalize(directory.as_path()).ok();
    auto state     = rstd_try(open_disk_index(
        { rstd::move(root), rstd::move(canonical) }, options, rstd::move(allocator)));
    return Ok(Database(rstd::move(state)));
}
auto Database::open_in(fs::Dir directory, PathBuf path, SharedAllocator allocator, Options options)
    -> Result<Database> {
    auto           canonical = rstd_try(fs::canonicalize(path.as_path()),
                                        disk_error("resolve cache directory"_str, rstd::move(_e)));
    CacheDirectory root { rstd::move(directory), Some(rstd::move(canonical)) };
    rstd_try(root.check_root());
    auto state = rstd_try(open_disk_index(rstd::move(root), options, rstd::move(allocator)));
    return Ok(Database(rstd::move(state)));
}

auto Database::clone() const -> Database {
    return Database(state_.clone());
}
auto Database::allocator() const -> const ArcAllocator& {
    return state_->allocator;
}

auto Database::erase(u64 id) const -> Result<bool> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_));
    if (! index->entries.get(id)) return Ok(false);
    rstd_try(index->remove(id));
    return Ok(true);
}

auto Database::lookup(const SmallStr& key, Stop stop) const -> Result<Lookup> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_, stop));
    (void)index->clean_pending();
    (void)index->prune();
    (void)index->make_room(u64());
    Lookup result { index->clock,
                    CacheVector<Snapshot>(index->allocator.clone()),
                    index->options.max_bytes != usize() };
    if (! result.writable || key.is_empty()) return Ok(rstd::move(result));
    for (auto id : index->ids(key)) {
        auto  entry = index->entries.get_mut(id);
        auto& item  = **entry;
        if (index->expired(item.last_use, timestamp())) {
            rstd_try(index->remove(id));
            continue;
        }
        auto opened = index->read_file(item.value.body, item.value.length);
        if (opened.is_err()) {
            rstd_try(index->remove(id));
            continue;
        }
        if (! item.verified) {
            auto checksum = body_checksum(opened->file, item.value.length, stop, index->allocator);
            if (! checksum || *checksum != item.value.checksum) {
                if (stop.is_canceled()) return Err(Error { ErrorCode::Canceled });
                rstd_try(index->remove(id));
                continue;
            }
            item.verified = true;
        }

        auto now      = rstd::time::SystemTime::now();
        item.last_use = timestamp(now);
        (void)opened->file.set_modified(now);
        result.candidates.push(Snapshot(id,
                                        item.value.variant.clone(),
                                        item.value.metadata.clone(),
                                        item.value.length,
                                        rstd::move(opened->file),
                                        item.pins.clone(),
                                        index->allocator.clone()));
    }
    return Ok(rstd::move(result));
}

auto Database::begin_write(SmallStr    key,
                           Bytes       variant,
                           u64         generation,
                           Option<u64> replacing,
                           Stop        stop) const -> Result<Writer> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_, stop));
    if (key.is_empty()) return Err(Error { ErrorCode::InvalidOptions, "empty cache key"_str });
    if (index->options.max_bytes == usize() || generation < index->latest_clear) {
        auto token =
            Arc<Atomic<WriteState>>::make_in(index->allocator.clone(), WriteState::Discarded);
        return Ok(Writer(state_.clone(), rstd::move(token), u64()));
    }
    auto id = rstd_try(
        index->start_pending(rstd::move(key), rstd::move(variant), generation, replacing, u64()));
    return Ok(Writer(state_.clone(), (*index->pending.get(id))->state.clone(), id));
}

auto Database::prepare_file(SmallStr    key,
                            Bytes       variant,
                            u64         generation,
                            u64         maximum,
                            Option<u64> replacing,
                            Stop        stop) const -> Result<PreparedFile> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_, stop));
    if (key.is_empty() || maximum == u64()) return Err(Error { ErrorCode::InvalidOptions });
    if (index->options.max_bytes == usize() || generation < index->latest_clear)
        return Err(Error { ErrorCode::Canceled });
    rstd_try(index->directory.check_root());
    auto id = rstd_try(
        index->start_pending(rstd::move(key), rstd::move(variant), generation, replacing, maximum));
    auto name = index->path("part-"_str, id);
    auto path = index->directory.root->join(name.as_path());
    return Ok(PreparedFile(Writer(state_.clone(), (*index->pending.get(id))->state.clone(), id),
                           rstd::move(path)));
}

auto Database::put(SmallStr key, u64 generation, Bytes body, Bytes metadata) const
    -> Result<CommitResult> {
    auto writer = rstd_try(begin_write(rstd::move(key), {}, generation));
    rstd_try(writer.write(body));
    return writer.commit(rstd::move(metadata));
}

auto Database::update(u64 id, u64 generation, Bytes variant, Bytes metadata, Stop stop) const
    -> Result<CommitResult> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_, stop));
    (void)index->prune();
    auto entry = index->entries.get_mut(id);
    if (index->options.max_bytes == usize() || ! entry || (*entry)->revision > generation ||
        index->latest_invalidation > generation)
        return Ok(CommitResult::Conflict);
    const auto& original = (*entry)->value;
    auto        record =
        disk_format::Record { original.key.clone(), rstd::move(variant), rstd::move(metadata),
                              original.body,        original.length,     original.checksum };
    CacheVector<u64> replaced(index->allocator.clone());
    for (auto other_id : index->ids(record.key)) {
        if (other_id == id) continue;
        const auto& other = **index->entries.get(other_id);
        if (other.value.variant.as_slice() != record.variant.as_slice()) continue;
        if (other.revision > generation) return Ok(CommitResult::Conflict);
        replaced.push(u64(other_id));
    }
    auto data = rstd_try(disk_format::encode(record, index->allocator));
    if (data.len() > index->options.max_metadata) return Err(Error { ErrorCode::TooLarge });
    auto room = index->make_room(u64(data.len().to_primitive()), record.key.as_str());
    if (room.is_err()) {
        auto error = rstd::move(room).unwrap_err();
        if (generation < index->latest_shrink && capacity_failure(error))
            return Ok(CommitResult::Conflict);
        return Err(rstd::move(error));
    }
    rstd_try(cache_available(*state_, stop));
    for (auto other_id : replaced) rstd_try(index->remove(other_id));
    rstd_try(index->publish_sidecar(id, data));
    auto& item         = **index->entries.get_mut(id);
    index->total       = index->total - item.sidecar_bytes + u64(data.len().to_primitive());
    item.value         = rstd::move(record);
    item.sidecar_bytes = u64(data.len().to_primitive());
    item.last_use      = timestamp();
    item.revision      = ++index->clock;
    return Ok(CommitResult::Published);
}

auto Database::invalidate(const SmallStr& key, Stop stop) const -> Result<empty> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_, stop));
    if (key.is_empty()) return Ok(empty {});
    index->latest_invalidation = ++index->clock;
    for (auto id : index->ids(key)) rstd_try(index->remove(id));
    return Ok(empty {});
}

auto Database::usage() const -> Result<Usage> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_));
    (void)index->clean_pending();
    (void)index->prune();
    (void)index->make_room(u64());
    return Ok(index->usage());
}
auto Database::clear() const -> Result<empty> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_));
    return index->clear();
}
auto Database::set_maximum(usize bytes) const -> Result<empty> {
    auto index = state_->index.lock().unwrap();
    rstd_try(cache_available(*state_));
    return index->set_maximum(bytes);
}
void Database::request_close() const {
    state_->closing.store(true, Ordering::Release);
}
auto Database::close() const -> Result<empty> {
    request_close();
    auto index = state_->index.lock().unwrap();
    if (! index->lock) return Ok(empty {});
    Vec<u64> abandoned;
    auto     items = index->pending.keys();
    while (auto id = items.next()) abandoned.push(u64(**id));
    for (auto id : abandoned) (void)index->discard_pending(id);
    (void)index->clean_retired();
    index->closed = true;
    if (index->pending.is_empty()) index->lock = None();
    return Ok(empty {});
}
} // namespace licache
