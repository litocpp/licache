#include <rstd/test/gtest.hpp>
import licache;

using namespace rstd::prelude;
using namespace rstd::literals;
using licache::Database;
using licache::CommitResult;
using rstd::bytes::Bytes;
using rstd::path::PathBuf;
using rstd::string::SmallStr;
namespace fs = rstd::fs;

namespace
{
auto key(ref<str> name) -> SmallStr {
    return SmallStr::make_in(name, rstd::alloc::ArcAllocator {});
}
auto blob(ref<str> data) -> Bytes {
    return Bytes::copy_from_slice(data.as_bytes());
}
void publish(const Database& db, ref<str> name) {
    auto view = db.lookup(key(name)).unwrap();
    EXPECT_EQ(
        db.put(key(name), view.generation, blob("image"_str), blob("dimensions"_str)).unwrap(),
        CommitResult::Published);
}
void age(const PathBuf& path) {
    auto file = fs::File::options().write(true).open(path.as_path()).unwrap();
    file.set_modified(rstd::time::SystemTime::from_unix_time(i64(1000), u32()).unwrap()).unwrap();
}
} // namespace

struct CacheCancellation {
    bool canceled {};
};
template<>
struct rstd::Impl<licache::StopSource, CacheCancellation> : rstd::ImplBase<CacheCancellation> {
    auto is_canceled() const -> bool { return this->self().canceled; }
};

TEST(Database, BorrowedStopReflectsCancellation) {
    auto              dir = fs::TempDir::make("licache-stop"_str).unwrap();
    auto              db  = Database::open(PathBuf::from(dir.path())).unwrap();
    CacheCancellation source;
    auto              stop = licache::Stop::from_ref(source);
    EXPECT_TRUE(db.lookup(key("item"_str), stop).is_ok());
    source.canceled = true;
    EXPECT_EQ(db.lookup(key("item"_str), stop).unwrap_err().code, licache::ErrorCode::Canceled);
    EXPECT_TRUE(db.lookup(key("item"_str)).is_ok());
}

TEST(Database, ClearFencesLateWritersAndKeepsPinnedBodies) {
    auto dir = fs::TempDir::make("licache-clear"_str).unwrap();
    auto db  = Database::open(PathBuf::from(dir.path())).unwrap();
    publish(db, "a"_str);
    {
        auto view = db.lookup(key("a"_str)).unwrap();
        EXPECT_EQ(view.candidates.len(), usize(1));
        auto& first = view.candidates[usize()];
        EXPECT_TRUE(first.metadata.as_slice() == "dimensions"_str.as_bytes());
        auto writer = db.begin_write(key("b"_str), {}, view.generation).unwrap();
        writer.write(blob("data"_str)).unwrap();
        EXPECT_EQ(db.usage().unwrap().pending_bytes, u64(4));
        db.clear().unwrap();
        EXPECT_EQ(writer.commit({}).unwrap(), CommitResult::Conflict);
        EXPECT_EQ(db.put(key("late"_str), view.generation, blob("late"_str)).unwrap(),
                  CommitResult::Conflict);
        EXPECT_TRUE(first.read(u64(1), usize(3)).unwrap().as_slice() == "mag"_str.as_bytes());
        EXPECT_TRUE(first.read(u64(5), usize(1)).is_err());
        EXPECT_EQ(db.usage().unwrap().retired_bytes, u64(5));
    }
    EXPECT_EQ(db.usage().unwrap().total_bytes(), u64());
    db.set_maximum(usize()).unwrap();
    EXPECT_FALSE(db.lookup(key("a"_str)).unwrap().writable);
    db.set_maximum(usize(1024)).unwrap();
    publish(db, "a"_str);
}

TEST(Database, RecoversVariantsAndUpdatesWithoutReplacingBody) {
    auto dir     = fs::TempDir::make("licache-versions"_str).unwrap();
    auto db      = Database::open(PathBuf::from(dir.path())).unwrap();
    auto version = db.lookup(key("k"_str)).unwrap().generation;
    for (auto name : { "red"_str, "blue"_str }) {
        auto writer = db.begin_write(key("k"_str), blob(name), version).unwrap();
        writer.write(blob(name)).unwrap();
        writer.write(blob("!"_str)).unwrap();
        EXPECT_EQ(writer.commit({}).unwrap(), CommitResult::Published);
    }
    auto stale = db.begin_write(key("k"_str), blob("red"_str), version).unwrap();
    EXPECT_EQ(stale.commit({}).unwrap(), CommitResult::Conflict);
    auto view = db.lookup(key("k"_str)).unwrap();
    EXPECT_EQ(view.candidates.len(), usize(2));
    auto id = view.candidates[usize()].id;
    EXPECT_EQ(db.update(id, view.generation, blob("blue"_str), blob("renewed"_str)).unwrap(),
              CommitResult::Published);
    db.close().unwrap();
    auto reopened = Database::open(PathBuf::from(dir.path())).unwrap();
    auto result   = reopened.lookup(key("k"_str)).unwrap();
    EXPECT_EQ(result.candidates.len(), usize(1));
    auto& only = result.candidates[usize()];
    EXPECT_EQ(only.id, id);
    EXPECT_TRUE(only.read_all().unwrap().as_slice() == "red!"_str.as_bytes());
    EXPECT_TRUE(only.metadata.as_slice() == "renewed"_str.as_bytes());
    EXPECT_TRUE(only.variant.as_slice() == "blue"_str.as_bytes());
}

TEST(Database, PersistsHitsForEvictionAndIdleExpiry) {
    auto dir  = fs::TempDir::make("licache-idle"_str).unwrap();
    auto root = PathBuf::from(dir.path());
    auto db   = Database::open(root.clone()).unwrap();
    publish(db, "a"_str);
    publish(db, "b"_str);
    auto weight = db.usage().unwrap().total_bytes() / u64(2);
    db.close().unwrap();
    for (auto path : { "body-1"_str, "entry-1"_str, "body-2"_str, "entry-2"_str })
        age(root.join(path));
    auto active = Database::open(root.clone()).unwrap();
    EXPECT_EQ(active.lookup(key("a"_str)).unwrap().candidates.len(), usize(1));
    active.close().unwrap();
    auto trimmed =
        Database::open(root.clone(), { .max_bytes = usize(weight.to_primitive()) }).unwrap();
    EXPECT_EQ(trimmed.lookup(key("a"_str)).unwrap().candidates.len(), usize(1));
    EXPECT_TRUE(trimmed.lookup(key("b"_str)).unwrap().candidates.is_empty());
    trimmed.close().unwrap();
    age(root.join("body-1"_str));
    auto expired = Database::open(root.clone(), { .max_idle_seconds = u64(60) }).unwrap();
    EXPECT_EQ(expired.usage().unwrap().total_bytes(), u64());
    EXPECT_TRUE(expired.lookup(key("a"_str)).unwrap().candidates.is_empty());
}

TEST(Database, RejectsDamagedMetadataAndBodyAndKeepsForeignFiles) {
    auto dir  = fs::TempDir::make("licache-damage"_str).unwrap();
    auto root = PathBuf::from(dir.path());
    auto db   = Database::open(root.clone()).unwrap();
    publish(db, "a"_str);
    publish(db, "b"_str);
    db.close().unwrap();
    for (auto file :
         { "entry-1"_str, "body-2"_str, "stage-3"_str, "part-3"_str, "body-4"_str, "notes"_str })
        fs::write(root.join(file).as_path(), "wrong"_str.as_bytes()).unwrap();
    auto fixed = Database::open(root.clone()).unwrap();
    EXPECT_TRUE(fixed.lookup(key("a"_str)).unwrap().candidates.is_empty());
    EXPECT_TRUE(fixed.lookup(key("b"_str)).unwrap().candidates.is_empty());
    EXPECT_TRUE(fs::metadata(root.join("notes"_str).as_path()).is_ok());
    for (auto file :
         { "body-1"_str, "entry-2"_str, "body-2"_str, "stage-3"_str, "part-3"_str, "body-4"_str })
        EXPECT_TRUE(fs::metadata(root.join(file).as_path()).is_err());
    EXPECT_EQ(fixed.usage().unwrap().total_bytes(), u64());
}

TEST(Database, RecoveryRejectsLinkedBodies) {
    auto temp = fs::TempDir::make("licache-link"_str).unwrap();
    auto root = PathBuf::from(temp.path());
    {
        auto db = Database::open(root.clone()).unwrap();
        publish(db, "saved"_str);
        db.close().unwrap();
    }
    auto body   = root.join("body-1"_str);
    auto target = root.join("original"_str);
    fs::rename(body.as_path(), target.as_path()).unwrap();
    auto linked = fs::soft_link(target.as_path(), body.as_path());
#if defined(_WIN32)
    if (linked.is_err() && linked.unwrap_err().raw_os_error() == Some(i32(1314)))
        GTEST_SKIP() << "Creating symbolic links needs developer mode or a privilege";
#endif
    ASSERT_TRUE(linked.is_ok());
    auto db = Database::open(root.clone()).unwrap();
    EXPECT_TRUE(db.lookup(key("saved"_str)).unwrap().candidates.is_empty());
    EXPECT_TRUE(fs::symlink_metadata(body.as_path()).is_err());
    EXPECT_TRUE(fs::read(target.as_path()).unwrap().as_slice() == "image"_str.as_bytes());
}

TEST(Database, RecoveryStaysInTheOpenedDirectory) {
    auto temp  = fs::TempDir::make("licache-dir"_str).unwrap();
    auto base  = PathBuf::from(temp.path());
    auto root  = base.join("cache"_str);
    auto moved = base.join("moved"_str);
    {
        auto db = Database::open(root.clone()).unwrap();
        publish(db, "saved"_str);
        db.close().unwrap();
    }
    auto dir = fs::Dir::open(root.as_path()).unwrap();
    fs::rename(root.as_path(), moved.as_path()).unwrap();
    fs::create_dir(root.as_path()).unwrap();
    auto nested = moved.join("nested"_str);
    fs::create_dir(nested.as_path()).unwrap();
    for (auto path : { &root, &moved, &nested })
        fs::write(path->join("stage-2"_str).as_path(), "partial"_str.as_bytes()).unwrap();

    auto db   = Database::open(rstd::move(dir)).unwrap();
    auto view = db.lookup(key("saved"_str)).unwrap();
    ASSERT_EQ(view.candidates.len(), usize(1));
    EXPECT_TRUE(view.candidates[usize()].read_all().unwrap().as_slice() == "image"_str.as_bytes());
    EXPECT_TRUE(fs::metadata(moved.join("stage-2"_str).as_path()).is_err());
    EXPECT_TRUE(fs::metadata(root.join("stage-2"_str).as_path()).is_ok());
    EXPECT_TRUE(fs::metadata(nested.join("stage-2"_str).as_path()).is_ok());
}

TEST(Database, ShrinkEvictsInUseOrderAndSkipsLiveReaders) {
    auto dir = fs::TempDir::make("licache-shrink"_str).unwrap();
    auto db  = Database::open(PathBuf::from(dir.path())).unwrap();
    publish(db, "a"_str);
    auto weight = db.usage().unwrap().published_bytes;
    auto pinned = db.lookup(key("a"_str)).unwrap();
    for (auto name : { "b"_str, "c"_str, "d"_str, "e"_str }) publish(db, name);
    db.set_maximum(usize(weight.to_primitive() * 2)).unwrap();
    EXPECT_EQ(db.usage().unwrap().published_bytes, weight * u64(2));
    EXPECT_TRUE(pinned.candidates[usize()].read_all().is_ok());
    EXPECT_EQ(db.lookup(key("e"_str)).unwrap().candidates.len(), usize(1));
    for (auto name : { "b"_str, "c"_str, "d"_str })
        EXPECT_TRUE(db.lookup(key(name)).unwrap().candidates.is_empty());
}
