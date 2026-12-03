#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace oslab::fs {

using Bytes = std::vector<std::uint8_t>;

enum class ErrorCode {
    invalid_argument, not_found, already_exists, not_directory, is_directory,
    directory_not_empty, no_space, file_too_large, io_error, corrupt,
    busy, closed, read_only
};

const char* error_name(ErrorCode code) noexcept;

class FsError : public std::runtime_error {
public:
    FsError(ErrorCode code, const std::string& message);
    ErrorCode code() const noexcept { return code_; }
private:
    ErrorCode code_;
};

enum class NodeType : std::uint32_t { file = 1, directory = 2 };

struct FormatOptions {
    std::uint64_t capacity_bytes = 512ULL * 1024 * 1024;
    std::uint32_t inode_count = 4096;
};

struct MountOptions {
    std::size_t cache_blocks = 64;
    bool read_only = false;
};

struct DirectoryEntry {
    std::string name;
    std::uint32_t inode;
    NodeType type;
    std::uint64_t size;
};

struct CacheStats {
    std::uint64_t hits = 0;
    std::uint64_t misses = 0;
    std::size_t capacity = 0;
    std::size_t resident = 0;
    double hit_rate() const noexcept {
        const auto total = hits + misses;
        return total ? static_cast<double>(hits) / static_cast<double>(total) : 0.0;
    }
};

struct StorageStats {
    std::uint64_t capacity_bytes;
    std::uint32_t block_size;
    std::uint32_t data_blocks;
    std::uint32_t free_data_blocks;
    std::uint32_t inode_count;
    std::uint32_t free_inodes;
    std::uint64_t max_file_bytes;
    CacheStats cache;
};

struct CheckReport {
    std::vector<std::string> issues;
    bool ok() const noexcept { return issues.empty(); }
};

struct ImageInfo {
    std::uint32_t format_version;
    std::uint32_t block_size;
    std::uint32_t inode_count;
    std::uint64_t capacity_bytes;
    std::string sha256;
};

// All public operations are serialized by one filesystem mutex. Workers must
// access storage through the server, rather than opening disk.img themselves.
class FileSystem {
public:
    static constexpr std::uint32_t block_size = 4096;
    static constexpr std::size_t max_name_bytes = 240;
    static constexpr std::uint64_t max_file_bytes =
        (12ULL + 1024ULL + 1024ULL * 1024ULL) * block_size;

    // Creates a NEW image. Never truncates or overwrites an existing image.
    static void format(const std::string& image, FormatOptions options = {});
    // Offline only: obtains the same exclusive mount lock, checks all metadata,
    // then hashes the complete image. Throws if mounted, corrupt or unreadable.
    static ImageInfo inspect_image(const std::string& image);

    explicit FileSystem(const std::string& image, MountOptions options = {});
    ~FileSystem();
    FileSystem(const FileSystem&) = delete;
    FileSystem& operator=(const FileSystem&) = delete;

    void mkdir(const std::string& path);
    Bytes read(const std::string& path);
    // Whole-file create/replace. Requires temporary space for the new contents
    // and a copy of the parent directory. Does not create missing parents.
    void write_atomic(const std::string& path, const Bytes& contents);
    void remove(const std::string& path); // directories must be empty
    std::vector<DirectoryEntry> list(const std::string& path);
    void sync();
    void close(); // explicit close reports sync errors; destructor cannot
    StorageStats stats();
    CheckReport check(); // read-only structural verification; no repair
    void set_cache_capacity(std::size_t blocks); // also clears cache/counters
    void reset_cache_stats(); // keeps resident blocks; use set_capacity for cold cache

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace oslab::fs

