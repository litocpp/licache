export module licache;
export import rstd;

using namespace rstd::prelude;
using namespace rstd::literals;
using rstd::alloc::ArcAllocator;
using rstd::alloc::SharedAllocator;
using rstd::bytes::Bytes;
using rstd::sync::Arc;
using rstd::string::SmallStr;

export namespace licache
{
struct Options {
    usize max_bytes { 128 * 1024 * 1024 };
    usize max_metadata { 256 * 1024 };
    // Zero keeps entries until capacity eviction or explicit invalidation.
    u64 max_idle_seconds {};
};

struct Usage {
    usize maximum_bytes;
    u64   published_bytes;
    u64   pending_bytes;
    u64   retired_bytes; // Pinned snapshots and files pending a removal retry.

    auto total_bytes() const -> u64 { return published_bytes + pending_bytes + retired_bytes; }
};

enum class ErrorCode
{
    Io,
    Capacity,
    TooLarge,
    Closed,
    Canceled,
    CacheMiss,
    Busy,
    InvalidOptions,
    Unsupported
};
struct Error {
    ErrorCode               code;
    ref<str>                operation { ""_str };
    Option<rstd::io::Error> cause {};
};
template<class T>
using Result = rstd::Result<T, Error>;

struct StopSource {
    template<class Self, class = void>
    struct Api {
        using Trait = StopSource;
        auto is_canceled() const -> bool { return rstd::trait_call<0>(this); }
    };
    template<class T>
    using Funcs = rstd::TraitFuncs<&T::is_canceled>;
};
struct Stop {
    Option<ref<rstd::dyn<StopSource>>> source;
    template<class T>
    static auto from_ref(const T& value [[clang::lifetimebound]]) -> Stop {
        return { Some(rstd::dyn<StopSource>::from_ref(value)) };
    }
    auto is_canceled() const -> bool {
        if (! source) return false;
        auto borrowed = *source;
        return borrowed->is_canceled();
    }
};

enum class CommitResult
{
    Published,
    Conflict
};

struct Snapshot {
    u64   id;
    Bytes variant;
    Bytes metadata;
    u64   length;

private:
    friend class Database;
    rstd::fs::File file_;
    Arc<empty>     pins_;
    ArcAllocator   allocator_;
    Snapshot(u64, Bytes, Bytes, u64, rstd::fs::File, Arc<empty>, ArcAllocator);

public:
    auto read(u64 offset, usize length) const -> Result<Bytes>;
    auto read_all() const -> Result<Bytes>;
};

struct Lookup {
    // Pass this value to begin_write, prepare_file, put or update to reject stale publications.
    u64                         generation;
    Vec<Snapshot, ArcAllocator> candidates;
    bool                        writable;
};

struct DatabaseState;
enum class WriteState;
class Writer {
    friend class Database;
    friend class PreparedFile;
    Arc<DatabaseState>                          cache_;
    Arc<rstd::sync::atomic::Atomic<WriteState>> state_;
    u64                                         id_;
    Writer(Arc<DatabaseState>, Arc<rstd::sync::atomic::Atomic<WriteState>>, u64);

public:
    Writer(Writer&&) noexcept;
    ~Writer();
    auto discarded() const -> bool;
    auto write(const Bytes&, Stop = {}) const -> Result<empty>;
    auto commit(Bytes metadata, Stop = {}) const -> Result<CommitResult>;
    void request_abort() const;
    auto abort() const -> Result<empty>;
};

// An external producer must write in place and close the file before read_all or commit.
// The path is valid until commit, abort or destruction. Finish the producer before releasing it.
class PreparedFile {
    friend class Database;
    Option<Writer>      writer_;
    rstd::path::PathBuf path_;
    PreparedFile(Writer, rstd::path::PathBuf);

public:
    PreparedFile(PreparedFile&&) noexcept;
    ~PreparedFile();
    auto path() const noexcept [[clang::lifetimebound]] -> ref<rstd::path::Path> {
        return path_.as_path();
    }
    auto read_all(Stop = {}) const -> Result<Bytes>;
    auto commit(Bytes metadata = {}, Stop = {}) -> Result<CommitResult>;
    auto abort() -> Result<empty>;
};

// Operations are synchronous. Each directory has a single owner, shared through clone().
class Database {
    Arc<DatabaseState> state_;
    explicit Database(Arc<DatabaseState> state);

public:
    Database(Database&&) noexcept;
    auto operator=(Database&&) noexcept -> Database&;
    ~Database();
    static auto open(rstd::path::PathBuf, Options = {}) -> Result<Database>;
    static auto open(rstd::fs::Dir, Options = {}) -> Result<Database>;
    static auto open_in(rstd::path::PathBuf, SharedAllocator, Options = {}) -> Result<Database>;
    static auto open_in(rstd::fs::Dir, SharedAllocator, Options = {}) -> Result<Database>;
    // Include the corresponding directory path to enable prepare_file on an open handle.
    static auto open_in(rstd::fs::Dir, rstd::path::PathBuf, SharedAllocator, Options)
        -> Result<Database>;
    auto clone() const -> Database;
    auto allocator() const -> const ArcAllocator&;
    auto lookup(const SmallStr& key, Stop = {}) const -> Result<Lookup>;
    auto begin_write(SmallStr    key,
                     Bytes       variant,
                     u64         generation,
                     Option<u64> replacing = None(),
                     Stop                  = {}) const -> Result<Writer>;
    // Reserves maximum body bytes until the producer finishes. Concurrent writers may conflict.
    auto prepare_file(SmallStr    key,
                      Bytes       variant,
                      u64         generation,
                      u64         maximum,
                      Option<u64> replacing = None(),
                      Stop                  = {}) const -> Result<PreparedFile>;
    auto put(SmallStr key, u64 generation, Bytes body, Bytes metadata = {}) const
        -> Result<CommitResult>;
    auto update(u64 id, u64 generation, Bytes variant, Bytes metadata, Stop = {}) const
        -> Result<CommitResult>;
    auto invalidate(const SmallStr& key, Stop = {}) const -> Result<empty>;
    auto erase(u64 id) const -> Result<bool>;
    auto usage() const -> Result<Usage>;
    auto clear() const -> Result<empty>;
    // Zero clears the store and disables writes. Existing snapshots remain readable.
    auto set_maximum(usize bytes) const -> Result<empty>;
    void request_close() const;
    // A live PreparedFile keeps the directory lock until its path is released.
    auto close() const -> Result<empty>;
};
} // namespace licache
