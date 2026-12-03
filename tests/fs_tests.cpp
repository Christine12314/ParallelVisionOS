#include "common/filesystem.hpp"
#include "disk.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <mutex>
#include <random>
#include <thread>

using namespace oslab::fs;
namespace host = std::filesystem;
namespace {
void require(bool condition, const std::string& message) {
    if (!condition) throw std::runtime_error(message);
}
template<class Fn> void expect(ErrorCode code, Fn&& action) {
    try { action(); }
    catch (const FsError& error) {
        if (error.code() == code) return;
        throw std::runtime_error("expected " + std::string(error_name(code)) + ", got " + error.what());
    }
    throw std::runtime_error("expected error " + std::string(error_name(code)));
}
Bytes pattern(std::size_t size, unsigned seed = 7) {
    Bytes out(size);
    for (std::size_t i = 0; i < size; ++i) out[i] = static_cast<std::uint8_t>((i * 37 + seed) % 251);
    return out;
}
Bytes text(const std::string& s) { return Bytes(s.begin(), s.end()); }
struct Fixture {
    host::path folder, image;
    explicit Fixture(std::uint64_t capacity = 8ULL*1024*1024, std::uint32_t inodes = 256) {
        const auto tick = std::chrono::steady_clock::now().time_since_epoch().count();
        std::random_device random;
        folder = host::temp_directory_path() / ("oslab-fs-test-" + std::to_string(tick) + "-" + std::to_string(random()));
        require(host::create_directory(folder), "cannot create unique test folder");
        image = folder / "disk.img";
        FileSystem::format(image.u8string(), {capacity, inodes});
    }
    ~Fixture() {
        // This is the unique directory created above; never remove a caller path.
        std::error_code ignored;
        host::remove_all(folder, ignored);
    }
    std::string path() const { return image.u8string(); }
};
void clean(FileSystem& fs) {
    const auto report = fs.check();
    require(report.ok(), report.ok() ? "" : report.issues.front());
}
void same_space(const StorageStats& a, const StorageStats& b) {
    require(a.free_data_blocks == b.free_data_blocks && a.free_inodes == b.free_inodes, "allocation leak");
}
void job_tree(FileSystem& fs) {
    fs.mkdir("/jobs"); fs.mkdir("/jobs/job-1"); fs.mkdir("/jobs/job-1/tiles");
    fs.write_atomic("/jobs/job-1/input.png", pattern(17003));
    fs.write_atomic("/jobs/job-1/manifest.json", text("{\"job_id\":\"job-1\",\"tile_count\":2}"));
    fs.write_atomic("/jobs/job-1/tiles/0.bin", pattern(256*256*3));
    fs.write_atomic("/jobs/job-1/tiles/1.bin", pattern(131, 3));
    fs.write_atomic("/jobs/job-1/result.png", pattern(29031));
    fs.write_atomic("/jobs/job-1/events.log", text("tile 0 committed\ntile 1 committed\n"));
}
void format_and_lock() {
    Fixture f;
    FileSystem fs(f.path());
    const auto s = fs.stats();
    require(s.capacity_bytes == 8*1024*1024 && s.block_size == 4096, "bad geometry");
    require(s.free_inodes == 255 && fs.list("/").empty(), "bad root");
    expect(ErrorCode::already_exists, [&] { FileSystem::format(f.path()); });
    expect(ErrorCode::busy, [&] { FileSystem other(f.path()); });
    expect(ErrorCode::busy, [&] { FileSystem::inspect_image(f.path()); });
    expect(ErrorCode::invalid_argument, [&] { FileSystem::format((f.folder/"bad.img").u8string(), {123, 8}); });
    clean(fs);
}
void directory_and_paths() {
    Fixture f; FileSystem fs(f.path()); const auto before = fs.stats();
    fs.mkdir("/jobs"); fs.mkdir("/jobs/id");
    fs.write_atomic("/jobs/id/a.bin", {0,1,0,255});
    require(fs.read("/jobs/id/a.bin") == Bytes({0,1,0,255}), "binary mismatch");
    const auto entries = fs.list("/jobs/id");
    require(entries.size() == 1 && entries[0].name == "a.bin" && entries[0].size == 4, "bad list");
    expect(ErrorCode::directory_not_empty, [&] { fs.remove("/jobs"); });
    expect(ErrorCode::already_exists, [&] { fs.mkdir("/jobs"); });
    expect(ErrorCode::is_directory, [&] { fs.write_atomic("/jobs", {}); });
    expect(ErrorCode::is_directory, [&] { fs.read("/jobs"); });
    expect(ErrorCode::not_directory, [&] { fs.list("/jobs/id/a.bin"); });
    expect(ErrorCode::not_directory, [&] { fs.mkdir("/jobs/id/a.bin/x"); });
    expect(ErrorCode::not_found, [&] { fs.read("/missing"); });
    expect(ErrorCode::not_found, [&] { fs.write_atomic("/missing/x", {}); });
    for (const auto& bad : {std::string(""), std::string("relative"), std::string("//x"),
         std::string("/a/"), std::string("/../x"), std::string("/./x"), std::string("/a\\b"),
         std::string("/a\0b",4), "/"+std::string(241,'x'), "/"+std::string(4096,'x')})
        expect(ErrorCode::invalid_argument, [&] { fs.mkdir(bad); });
    expect(ErrorCode::invalid_argument, [&] { fs.remove("/"); });
    const auto long_name = "/"+std::string(240,'x');
    fs.write_atomic(long_name, {}); require(fs.read(long_name).empty(), "empty file mismatch"); fs.remove(long_name);
    fs.write_atomic("/jobs/id/中文.bin", text("utf8")); fs.remove("/jobs/id/中文.bin");
    fs.remove("/jobs/id/a.bin"); fs.remove("/jobs/id"); fs.remove("/jobs");
    same_space(before, fs.stats()); clean(fs);
}
void indexing_and_reclaim() {
    Fixture f(24ULL*1024*1024); FileSystem fs(f.path()); const auto before = fs.stats();
    for (const std::size_t size : {0U,1U,4095U,4096U,4097U,49152U,49153U,4243456U,4243463U}) {
        const auto bytes = pattern(size);
        fs.write_atomic("/image", bytes);
        require(fs.read("/image") == bytes, "direct/single/double boundary mismatch"); clean(fs);
    }
    fs.remove("/image"); same_space(before, fs.stats()); clean(fs);
}
void normal_restart() {
    Fixture f;
    { FileSystem fs(f.path()); job_tree(fs); clean(fs); fs.sync(); fs.close();
      expect(ErrorCode::closed, [&] { fs.list("/"); }); fs.close(); }
    { FileSystem fs(f.path());
      require(fs.read("/jobs/job-1/input.png") == pattern(17003), "input lost on restart");
      require(fs.read("/jobs/job-1/tiles/0.bin") == pattern(256*256*3), "tile lost on restart");
      require(fs.read("/jobs/job-1/result.png") == pattern(29031), "result lost on restart"); clean(fs); }
    { FileSystem fs(f.path(), {16,true});
      expect(ErrorCode::read_only, [&] { fs.mkdir("/blocked"); });
      expect(ErrorCode::read_only, [&] { fs.remove("/jobs"); }); clean(fs); }
}
std::uint32_t storage_cost(std::uint32_t blocks) {
    const auto extra = blocks > 1036 ? blocks-1036 : 0;
    return blocks + (blocks > 12 ? 1U : 0U) + (extra ? 1U+(extra+1023)/1024 : 0U);
}
void full_disk_and_failed_replace() {
    Fixture f(1024*1024, 64); FileSystem fs(f.path());
    fs.write_atomic("/keep", pattern(9000)); const auto before = fs.stats();
    expect(ErrorCode::no_space, [&] { fs.write_atomic("/keep", pattern(std::size_t(before.free_data_blocks)*4096)); });
    require(fs.read("/keep") == pattern(9000), "failed overwrite destroyed old file");
    same_space(before, fs.stats());
    std::uint32_t n = 0;
    while (storage_cost(n+1) <= before.free_data_blocks) ++n;
    // Fill all staged space with file data; publishing its parent then fails.
    expect(ErrorCode::no_space, [&] { fs.write_atomic("/unpublished", pattern(std::size_t(n)*4096)); });
    expect(ErrorCode::not_found, [&] { fs.read("/unpublished"); });
    same_space(before, fs.stats()); clean(fs);
    fs.remove("/keep");
    const auto empty = fs.stats(); n = 0;
    while (storage_cost(n+1)+1 <= empty.free_data_blocks) ++n;
    fs.write_atomic("/fill", pattern(std::size_t(n)*4096));
    require(fs.stats().free_data_blocks == 0, "test must reach a completely full image");
    expect(ErrorCode::no_space, [&] { fs.write_atomic("/no-space", {1}); });
    fs.remove("/fill"); same_space(empty, fs.stats());
    fs.write_atomic("/reused", pattern(17000)); require(fs.read("/reused") == pattern(17000), "space not reusable"); clean(fs);
}
void inode_exhaustion() {
    Fixture f(1024*1024, 8); FileSystem fs(f.path());
    for (int i = 0; i < 7; ++i) fs.write_atomic("/"+std::to_string(i), {});
    require(fs.stats().free_inodes == 0, "test must exhaust inodes");
    const auto before = fs.stats();
    expect(ErrorCode::no_space, [&] { fs.write_atomic("/overflow", {}); });
    expect(ErrorCode::no_space, [&] { fs.write_atomic("/0", {1}); });
    require(fs.read("/0").empty(), "failed inode allocation destroyed old contents"); same_space(before, fs.stats());
    fs.remove("/1"); fs.write_atomic("/0", {1}); require(fs.read("/0") == Bytes({1}), "inode not reusable"); clean(fs);
}
void concurrent_operations() {
    Fixture f; FileSystem fs(f.path()); fs.mkdir("/tiles");
    std::vector<std::thread> threads;
    std::vector<std::string> errors; std::mutex errors_mutex;
    for (unsigned t = 0; t < 8; ++t) threads.emplace_back([&,t] {
        try {
            for (unsigned i = 0; i < 12; ++i) {
                const auto path = "/tiles/"+std::to_string(t)+"-"+std::to_string(i);
                const auto bytes = pattern(1000+i*37, t);
                fs.write_atomic(path, bytes); require(fs.read(path) == bytes, "concurrent content mismatch");
            }
        } catch (const std::exception& e) { std::lock_guard<std::mutex> lock(errors_mutex); errors.push_back(e.what()); }
    });
    for (auto& thread : threads) thread.join();
    require(errors.empty(), errors.empty() ? "" : errors.front());
    require(fs.list("/tiles").size() == 96, "lost directory entries"); clean(fs);
    fs.write_atomic("/shared", Bytes(16384, 0)); threads.clear();
    for (unsigned t = 0; t < 4; ++t) threads.emplace_back([&,t] {
        try {
            for (int i = 0; i < 12; ++i) {
                fs.write_atomic("/shared", Bytes(16384, static_cast<std::uint8_t>(t+1)));
                const auto bytes = fs.read("/shared");
                require(bytes.size() == 16384 && std::all_of(bytes.begin(), bytes.end(), [&](auto x) { return x == bytes[0]; }),
                        "partial overwrite became visible");
            }
        } catch (const std::exception& e) { std::lock_guard<std::mutex> lock(errors_mutex); errors.push_back(e.what()); }
    });
    for (auto& thread : threads) thread.join();
    require(errors.empty(), errors.empty() ? "" : errors.front()); clean(fs);
    // Shrink an indirect directory across the 12-block boundary and reclaim it.
    for (unsigned i = 0; i < 110; ++i) fs.write_atomic("/tiles/extra-"+std::to_string(i), {});
    require(fs.list("/tiles").size() == 206, "large directory mismatch");
    for (const auto& e : fs.list("/tiles")) fs.remove("/tiles/"+e.name);
    fs.remove("/tiles"); clean(fs);
}
void lru_correctness() {
    Fixture f; FileSystem fs(f.path());
    fs.write_atomic("/a", Bytes(4096, 1)); fs.write_atomic("/b", Bytes(4096, 2));
    for (const std::size_t capacity : {0U,2U,3U}) {
        fs.set_cache_capacity(capacity);
        require(fs.read("/a") == Bytes(4096,1), "cache read a");
        require(fs.read("/b") == Bytes(4096,2), "cache read b");
        require(fs.read("/a") == Bytes(4096,1), "cache eviction corrupted a");
        const auto s = fs.stats().cache;
        require(s.hits == (capacity == 0 ? 0U : capacity == 2 ? 2U : 3U), "wrong LRU hits");
        require(s.hits+s.misses == 6 && s.resident <= capacity, "wrong cache counters");
    }
    fs.write_atomic("/a", Bytes(4096,9));
    require(fs.read("/a") == Bytes(4096,9), "stale data after write-through");
    fs.remove("/b"); fs.write_atomic("/b", Bytes(4096,3));
    require(fs.read("/b") == Bytes(4096,3), "stale cached reused block"); clean(fs);
}
void offline_backup_restore() {
    Fixture f; const auto backup = f.folder/"backup.img";
    { FileSystem fs(f.path()); job_tree(fs); fs.close(); }
    const auto original = FileSystem::inspect_image(f.path());
    host::copy_file(f.image, backup);
    require(FileSystem::inspect_image(backup.u8string()).sha256 == original.sha256, "backup hash mismatch");
    { FileSystem fs(f.path()); fs.write_atomic("/jobs/job-1/result.png", {9}); fs.remove("/jobs/job-1/tiles/1.bin"); }
    require(FileSystem::inspect_image(f.path()).sha256 != original.sha256, "mutation not reflected in image hash");
    host::copy_file(backup, f.image, host::copy_options::overwrite_existing);
    require(FileSystem::inspect_image(f.path()).sha256 == original.sha256, "restored image hash mismatch");
    FileSystem fs(f.path()); require(fs.read("/jobs/job-1/result.png") == pattern(29031), "restored result mismatch");
    require(fs.read("/jobs/job-1/tiles/1.bin") == pattern(131,3), "restored tile missing"); clean(fs);
}
void corrupt_images() {
    Fixture f;
    { std::fstream out(f.image, std::ios::binary|std::ios::in|std::ios::out); out.put('X'); }
    expect(ErrorCode::corrupt, [&] { FileSystem fs(f.path()); });
    Fixture truncated; host::resize_file(truncated.image, 100);
    expect(ErrorCode::corrupt, [&] { FileSystem fs(truncated.path()); });
    Fixture bitmap;
    { std::fstream out(bitmap.image, std::ios::binary|std::ios::in|std::ios::out);
      // Default small image has inode bitmap at block 1 and block bitmap at 2.
      // Mark the final data block allocated without an owning inode.
      out.seekp(2*4096 + (8*1024*1024/4096-1)/8); const char value = static_cast<char>(0x80); out.write(&value,1); }
    { FileSystem fs(bitmap.path()); require(!fs.check().ok(), "orphan block not detected"); }
    expect(ErrorCode::corrupt, [&] { FileSystem::inspect_image(bitmap.path()); });
    Fixture oversized;
    std::uint32_t inode;
    { FileSystem fs(oversized.path()); fs.write_atomic("/bad", {1}); inode = fs.list("/")[0].inode; }
    { std::fstream out(oversized.image, std::ios::binary|std::ios::in|std::ios::out);
      out.seekp(3*4096 + static_cast<std::streamoff>(inode)*128+8);
      const auto size = FileSystem::max_file_bytes+1;
      for (unsigned i=0; i<8; ++i) out.put(static_cast<char>(size>>(8*i))); }
    { FileSystem fs(oversized.path()); expect(ErrorCode::corrupt, [&] { fs.read("/bad"); }); require(!fs.check().ok(), "oversized inode accepted"); }
}
void hash_vectors() {
    detail::Sha256 empty;
    require(empty.finish() == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", "empty SHA-256");
    detail::Sha256 abc; const auto bytes = text("abc"); abc.update(bytes.data(), bytes.size());
    require(abc.finish() == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", "abc SHA-256");
    detail::Sha256 million; const Bytes chunk(1000, 'a');
    for (int i = 0; i < 1000; ++i) million.update(chunk.data(), chunk.size());
    require(million.finish() == "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0", "streamed SHA-256");
}
#ifdef OSLAB_FS_TESTING
void injected_io_failures() {
    namespace faults = detail::testing;
    // Sweep failures across data writes, bitmap updates, inode publication and
    // both fsync calls. The one-shot fault allows rollback itself to complete.
    for (int mode = 0; mode < 2; ++mode) {
        const int points = mode == 0 ? 9 : 3;
        for (int point = 0; point < points; ++point) {
            Fixture f; FileSystem fs(f.path()); fs.write_atomic("/keep", pattern(5000));
            const auto before = fs.stats(); bool failed = false;
            if (mode == 0) faults::fail_write_after(static_cast<std::size_t>(point));
            else faults::fail_sync_after(static_cast<std::size_t>(point));
            try { fs.write_atomic("/keep", pattern(6000,3)); }
            catch (const FsError& e) { require(e.code() == ErrorCode::io_error, "wrong injected error"); failed = true; }
            faults::clear_faults();
            require(fs.read("/keep") == (failed ? pattern(5000) : pattern(6000,3)), "failed commit was published");
            same_space(before, fs.stats()); clean(fs); fs.close();
            FileSystem reopened(f.path()); clean(reopened);
            require(reopened.read("/keep") == (failed ? pattern(5000) : pattern(6000,3)), "rollback not persisted");
        }
    }
    for (std::size_t point = 0; point < 6; ++point) {
        Fixture f; FileSystem fs(f.path()); fs.write_atomic("/a", {1}); fs.write_atomic("/b", {2});
        const auto before = fs.stats(); bool failed = false;
        faults::fail_write_after(point);
        try { fs.remove("/a"); } catch (const FsError&) { failed = true; }
        faults::clear_faults();
        require(fs.read("/b") == Bytes({2}), "delete damaged sibling");
        if (failed) { require(fs.read("/a") == Bytes({1}), "delete rollback failed"); same_space(before, fs.stats()); }
        else expect(ErrorCode::not_found, [&] { fs.read("/a"); });
        clean(fs);
    }
}
#endif
} // namespace

int main() {
    const std::vector<std::pair<std::string, std::function<void()>>> cases = {
        {"format, validation and exclusive mount", format_and_lock},
        {"directories, binary I/O, paths and reclaim", directory_and_paths},
        {"direct/single/double index boundaries", indexing_and_reclaim},
        {"job data, normal restart and read-only mode", normal_restart},
        {"full disk, failed publication and space reuse", full_disk_and_failed_replace},
        {"inode exhaustion and reuse", inode_exhaustion},
        {"concurrent writes, atomic reads and directory shrinking", concurrent_operations},
        {"deterministic LRU and write-through coherence", lru_correctness},
        {"offline image backup and restore", offline_backup_restore},
        {"corrupt/truncated images and file size limit", corrupt_images},
        {"SHA-256 known vectors", hash_vectors},
#ifdef OSLAB_FS_TESTING
        {"injected write/sync failures and rollback", injected_io_failures},
#endif
    };
    unsigned failed = 0;
    for (const auto& [name, run] : cases) {
        try { run(); std::cout << "[PASS] " << name << '\n'; }
        catch (const std::exception& e) {
#ifdef OSLAB_FS_TESTING
            detail::testing::clear_faults();
#endif
            ++failed; std::cerr << "[FAIL] " << name << ": " << e.what() << '\n';
        }
    }
    std::cout << cases.size()-failed << '/' << cases.size() << " groups passed\n";
    return failed ? 1 : 0;
}
