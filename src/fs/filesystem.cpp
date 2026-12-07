#include "common/filesystem.hpp"
#include "disk.hpp"
#include "sha256.hpp"
#include <algorithm>
#include <array>
#include <cstring>
#include <exception>
#include <cstdlib>
#include <cerrno>
#include <filesystem>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#endif
#include <limits>
#include <list>
#include <map>
#include <mutex>
#include <set>
#include <unordered_map>
#include <utility>

namespace oslab::fs {

const char* error_name(ErrorCode code) noexcept {
    switch (code) {
#define FS_ERROR_NAME(name) case ErrorCode::name: return #name;
        FS_ERROR_NAME(invalid_argument) FS_ERROR_NAME(not_found)
        FS_ERROR_NAME(already_exists) FS_ERROR_NAME(not_directory)
        FS_ERROR_NAME(is_directory) FS_ERROR_NAME(directory_not_empty)
        FS_ERROR_NAME(no_space) FS_ERROR_NAME(file_too_large)
        FS_ERROR_NAME(io_error) FS_ERROR_NAME(corrupt) FS_ERROR_NAME(busy)
        FS_ERROR_NAME(closed) FS_ERROR_NAME(read_only)
#undef FS_ERROR_NAME
    }
    return "unknown";
}
FsError::FsError(ErrorCode code, const std::string& message)
    : std::runtime_error(std::string(error_name(code)) + ": " + message), code_(code) {}

namespace {
void crash_checkpoint(const char* name) {
#ifdef OSLAB_FS_TESTING
    const auto* requested = std::getenv("PV_TEST_CRASH_AT");
    if (requested && std::strcmp(requested, name)==0) std::_Exit(86);
#else
    (void)name;
#endif
}
constexpr std::uint32_t bs = FileSystem::block_size;
constexpr std::uint32_t inode_bytes = 128, dir_bytes = 256, direct_count = 12, fanout = bs / 4;
using Block = std::array<std::uint8_t, bs>;
using RawNode = std::array<std::uint8_t, inode_bytes>;

std::uint32_t u32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) |
           (std::uint32_t(p[2]) << 16) | (std::uint32_t(p[3]) << 24);
}
std::uint64_t u64(const std::uint8_t* p) {
    return u32(p) | (std::uint64_t(u32(p + 4)) << 32);
}
void put32(std::uint8_t* p, std::uint32_t n) {
    for (unsigned i = 0; i < 4; ++i) p[i] = static_cast<std::uint8_t>(n >> (8 * i));
}
void put64(std::uint8_t* p, std::uint64_t n) {
    put32(p, static_cast<std::uint32_t>(n)); put32(p + 4, static_cast<std::uint32_t>(n >> 32));
}
std::uint32_t header_hash(const std::uint8_t* p) {
    std::uint32_t h = 2166136261U;
    for (unsigned i = 0; i < 80; ++i) { h ^= p[i]; h *= 16777619U; }
    return h;
}
std::uint32_t blocks_for(std::uint64_t bytes) {
    return static_cast<std::uint32_t>((bytes + bs - 1) / bs);
}
bool bit(const Bytes& map, std::uint32_t i) { return (map[i / 8] & (1U << (i % 8))) != 0; }
void set_bit(Bytes& map, std::uint32_t i, bool used) {
    const auto mask = static_cast<std::uint8_t>(1U << (i % 8));
    if (used) map[i / 8] |= mask;
    else map[i / 8] &= static_cast<std::uint8_t>(~mask);
}
[[noreturn]] void corrupt(const std::string& text) { throw FsError(ErrorCode::corrupt, text); }

struct Layout {
    std::uint64_t capacity;
    std::uint32_t total, inodes, ib_start, ib_blocks, db_start, db_blocks;
    std::uint32_t it_start, it_blocks, data_start;
};
Layout layout_for(FormatOptions o) {
    if (o.capacity_bytes % bs || o.capacity_bytes < 64ULL * bs ||
        o.capacity_bytes / bs > std::numeric_limits<std::uint32_t>::max() ||
        o.inode_count < 8 || o.inode_count > 1024 * 1024)
        throw FsError(ErrorCode::invalid_argument,
                      "capacity must be a multiple of 4096, >= 256 KiB; inodes must be 8..1048576");
    Layout l{};
    l.capacity = o.capacity_bytes;
    l.total = static_cast<std::uint32_t>(o.capacity_bytes / bs);
    l.inodes = o.inode_count;
    l.ib_start = 1;
    l.ib_blocks = blocks_for((std::uint64_t(l.inodes) + 7) / 8);
    l.db_start = l.ib_start + l.ib_blocks;
    l.db_blocks = blocks_for((std::uint64_t(l.total) + 7) / 8);
    l.it_start = l.db_start + l.db_blocks;
    l.it_blocks = blocks_for(std::uint64_t(l.inodes) * inode_bytes);
    l.data_start = l.it_start + l.it_blocks;
    if (std::uint64_t(l.data_start) + 8 > l.total)
        throw FsError(ErrorCode::invalid_argument, "inode table leaves insufficient data space");
    return l;
}
Block encode_super(const Layout& l) {
    Block b{};
    std::memcpy(b.data(), "OSLABFS1", 8);
    put32(b.data()+8, 1); put32(b.data()+12, bs); put64(b.data()+16, l.capacity);
    const std::uint32_t values[] = {l.total, l.inodes, l.ib_start, l.ib_blocks,
        l.db_start, l.db_blocks, l.it_start, l.it_blocks, l.data_start, 0,
        inode_bytes, dir_bytes, static_cast<std::uint32_t>(FileSystem::max_name_bytes), direct_count};
    for (unsigned i = 0; i < 14; ++i) put32(b.data()+24+4*i, values[i]);
    put32(b.data()+80, header_hash(b.data()));
    return b;
}
Layout decode_super(const Block& b, std::uint64_t actual_size) {
    if (std::memcmp(b.data(), "OSLABFS1", 8) || u32(b.data()+8) != 1 || u32(b.data()+12) != bs ||
        u32(b.data()+80) != header_hash(b.data())) corrupt("bad superblock magic/version/checksum");
    Layout l{};
    try { l = layout_for({u64(b.data()+16), u32(b.data()+28)}); }
    catch (const FsError&) { corrupt("invalid superblock geometry"); }
    const auto expected = encode_super(l);
    if (actual_size != l.capacity || b != expected) corrupt("image length or layout mismatch");
    return l;
}

struct Node {
    NodeType type = NodeType::file;
    std::uint64_t size = 0;
    std::array<std::uint32_t, direct_count> direct{};
    std::uint32_t single = 0, doubly = 0;
};
RawNode encode_node(const Node& n) {
    RawNode b{};
    put32(b.data(), 1); put32(b.data()+4, static_cast<std::uint32_t>(n.type));
    put64(b.data()+8, n.size);
    for (unsigned i = 0; i < direct_count; ++i) put32(b.data()+16+4*i, n.direct[i]);
    put32(b.data()+64, n.single); put32(b.data()+68, n.doubly);
    return b;
}
Node decode_node(const RawNode& b) {
    if (u32(b.data()) != 1 || (u32(b.data()+4) != 1 && u32(b.data()+4) != 2))
        corrupt("invalid inode state/type");
    Node n;
    n.type = static_cast<NodeType>(u32(b.data()+4)); n.size = u64(b.data()+8);
    if (n.size > FileSystem::max_file_bytes ||
        (n.type == NodeType::directory && n.size % dir_bytes)) corrupt("invalid inode size");
    for (unsigned i = 0; i < direct_count; ++i) n.direct[i] = u32(b.data()+16+4*i);
    n.single = u32(b.data()+64); n.doubly = u32(b.data()+68);
    return n;
}

void validate_name(const std::string& name) {
    if (name.empty() || name.size() > FileSystem::max_name_bytes || name == "." || name == ".." ||
        name.find_first_of("/\\") != std::string::npos || name.find('\0') != std::string::npos)
        throw FsError(ErrorCode::invalid_argument, "invalid path component");
}
std::vector<std::string> split_path(const std::string& path) {
    if (path.empty() || path[0] != '/' || path.size() > 4096)
        throw FsError(ErrorCode::invalid_argument, "absolute path required; maximum 4096 bytes");
    std::vector<std::string> out;
    if (path == "/") return out;
    std::size_t start = 1;
    while (start <= path.size()) {
        const auto end = path.find('/', start);
        auto name = path.substr(start, end == std::string::npos ? end : end-start);
        validate_name(name); out.push_back(std::move(name));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return out;
}
struct DirRecord { std::string name; std::uint32_t inode; NodeType type; };
Bytes encode_dir(const std::vector<DirRecord>& entries) {
    Bytes bytes(entries.size() * dir_bytes, 0);
    for (std::size_t i = 0; i < entries.size(); ++i) {
        const auto& e = entries[i]; auto* p = bytes.data() + i * dir_bytes;
        put32(p, e.inode); put32(p+4, static_cast<std::uint32_t>(e.type));
        put32(p+8, static_cast<std::uint32_t>(e.name.size()));
        std::memcpy(p+16, e.name.data(), e.name.size());
    }
    return bytes;
}

// Only data-area blocks (including indirect index blocks) are cached. Metadata
// bitmaps and inode records bypass the cache. Writes never leave dirty blocks.
class LruCache {
    struct Item { Block bytes; std::list<std::uint32_t>::iterator position; };
    std::size_t capacity_;
    std::uint64_t hits_ = 0, misses_ = 0;
    std::list<std::uint32_t> order_;
    std::unordered_map<std::uint32_t, Item> items_;
public:
    explicit LruCache(std::size_t capacity) : capacity_(capacity) {}
    bool get(std::uint32_t id, Block& bytes) {
        auto it = items_.find(id);
        if (it == items_.end()) { ++misses_; return false; }
        ++hits_; order_.splice(order_.begin(), order_, it->second.position);
        bytes = it->second.bytes; return true;
    }
    void put(std::uint32_t id, const Block& bytes) {
        if (!capacity_) return;
        auto it = items_.find(id);
        if (it != items_.end()) {
            it->second.bytes = bytes;
            order_.splice(order_.begin(), order_, it->second.position); return;
        }
        if (items_.size() == capacity_) { items_.erase(order_.back()); order_.pop_back(); }
        order_.push_front(id);
        try { items_.emplace(id, Item{bytes, order_.begin()}); }
        catch (...) { order_.pop_front(); throw; }
    }
    void invalidate(std::uint32_t id) {
        auto it = items_.find(id);
        if (it != items_.end()) { order_.erase(it->second.position); items_.erase(it); }
    }
    void reset(std::size_t capacity) { items_.clear(); order_.clear(); capacity_ = capacity; reset_stats(); }
    void reset_stats() { hits_ = 0; misses_ = 0; }
    CacheStats stats() const { return {hits_, misses_, capacity_, items_.size()}; }
};
} // namespace

struct FileSystem::Impl {
    detail::Disk disk;
    std::filesystem::path journal;
    Layout layout{};
    Bytes inode_map, data_map;
    LruCache cache;
    bool read_only, closed = false, healthy = true;
    std::mutex mutex;

    Impl(const std::string& path, MountOptions options)
        : disk(path, false, options.read_only), journal(std::filesystem::canonical(std::filesystem::u8path(path))),
          cache(options.cache_blocks), read_only(options.read_only) {
        if (disk.size() < bs) corrupt("truncated superblock");
        Block b{}; disk.read(0, b.data(), b.size());
        layout = decode_super(b, disk.size());
        journal += ".undo";
        recover();
        inode_map.resize(std::size_t(layout.ib_blocks) * bs);
        data_map.resize(std::size_t(layout.db_blocks) * bs);
        disk.read(std::uint64_t(layout.ib_start)*bs, inode_map.data(), inode_map.size());
        disk.read(std::uint64_t(layout.db_start)*bs, data_map.data(), data_map.size());
        if (!bit(inode_map, 0)) corrupt("root inode is not allocated");
        for (std::uint32_t i = 0; i < layout.data_start; ++i)
            if (!bit(data_map, i)) corrupt("metadata blocks not reserved");
        if (load_node(0).type != NodeType::directory) corrupt("root is not a directory");
    }
    using Undo = std::map<std::uint64_t, Bytes>;
    static std::string digest(const Bytes& bytes, std::size_t length) {
        detail::Sha256 hash;
        hash.update(bytes.data(), length);
        return hash.finish();
    }
    void sync_journal_directory() {
#ifndef _WIN32
        const int fd = ::open(journal.parent_path().c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fd < 0) throw FsError(ErrorCode::io_error, "cannot open journal directory");
        int result;
        do { result = ::fsync(fd); } while (result < 0 && errno == EINTR);
        ::close(fd);
        if (result < 0) throw FsError(ErrorCode::io_error, "cannot sync journal directory");
#endif
    }
    void publish_undo(const Undo& records) {
        Bytes bytes(24);
        std::memcpy(bytes.data(), "PVUNDO01", 8);
        put64(bytes.data()+8, layout.capacity);
        put64(bytes.data()+16, records.size());
        for (const auto& [offset, data] : records) {
            const auto at = bytes.size();
            bytes.resize(at+16);
            put64(bytes.data()+at, offset);
            put64(bytes.data()+at+8, data.size());
            bytes.insert(bytes.end(), data.begin(), data.end());
        }
        const auto hash = digest(bytes, bytes.size());
        bytes.insert(bytes.end(), hash.begin(), hash.end());
        auto staged = journal; staged += ".tmp";
        std::filesystem::remove(staged);
        {
            detail::Disk log(staged.u8string(), true);
            log.write(0, bytes.data(), bytes.size());
            log.sync();
        }
#ifdef _WIN32
        if (!MoveFileExW(staged.c_str(), journal.c_str(), MOVEFILE_WRITE_THROUGH))
            throw FsError(ErrorCode::io_error, "cannot publish undo journal");
#else
        std::filesystem::rename(staged, journal);
#endif
        sync_journal_directory();
    }
    void clear_undo() {
        if (!std::filesystem::remove(journal))
            throw FsError(ErrorCode::io_error, "undo journal disappeared");
        sync_journal_directory();
    }
    void recover() {
        if (!std::filesystem::exists(journal)) return;
        if (read_only) throw FsError(ErrorCode::busy, "pending undo: mount writable before inspection");
        Undo records;
        {
            detail::Disk log(journal.u8string(), false, true);
            const auto size = log.size();
            if (size < 88 || size > 2*layout.capacity ||
                size > std::numeric_limits<std::size_t>::max()) corrupt("invalid undo length");
            Bytes bytes(static_cast<std::size_t>(size));
            log.read(0, bytes.data(), bytes.size());
            const auto end = bytes.size()-64;
            if (std::memcmp(bytes.data(), "PVUNDO01", 8) || u64(bytes.data()+8)!=layout.capacity ||
                digest(bytes,end)!=std::string(bytes.begin()+static_cast<std::ptrdiff_t>(end),bytes.end()))
                corrupt("undo journal checksum or geometry mismatch");
            auto count=u64(bytes.data()+16);
            std::size_t pos=24;
            std::uint64_t previous_end=bs;
            while (count--) {
                if (end-pos<16) corrupt("truncated undo entry");
                const auto offset=u64(bytes.data()+pos), length=u64(bytes.data()+pos+8);
                pos+=16;
                if (offset<previous_end || offset>=layout.capacity || !length ||
                    length>layout.capacity-offset || length>end-pos) corrupt("invalid undo region");
                records.emplace(offset, Bytes(bytes.data()+pos, bytes.data()+pos+static_cast<std::size_t>(length)));
                pos+=static_cast<std::size_t>(length);
                previous_end=offset+length;
            }
            if (pos!=end || records.empty()) corrupt("invalid undo entry count");
        }
        for (const auto& [offset,data] : records) {
            disk.write(offset,data.data(),data.size());
            crash_checkpoint("recover_write");
        }
        disk.sync();
        clear_undo();
    }
    void ensure_open(bool writing = false) const {
        if (closed) throw FsError(ErrorCode::closed, "filesystem has been closed");
        if (!healthy) throw FsError(ErrorCode::io_error, "metadata rollback failed; stop service and inspect image");
        if (writing && read_only) throw FsError(ErrorCode::read_only, "image mounted read-only");
    }
    std::uint64_t inode_offset(std::uint32_t id) const {
        if (id >= layout.inodes) corrupt("inode index out of range");
        return std::uint64_t(layout.it_start)*bs + std::uint64_t(id)*inode_bytes;
    }
    RawNode raw_node(std::uint32_t id) {
        RawNode raw{}; disk.read(inode_offset(id), raw.data(), raw.size()); return raw;
    }
    Node load_node(std::uint32_t id) {
        if (id >= layout.inodes || !bit(inode_map, id)) corrupt("reference to free/out-of-range inode");
        return decode_node(raw_node(id));
    }
    void validate_block(std::uint32_t id) const {
        if (id < layout.data_start || id >= layout.total || !bit(data_map, id))
            corrupt("reference to free/out-of-range data block");
    }
    Block read_block(std::uint32_t id) {
        validate_block(id);
        Block b{};
        if (!cache.get(id, b)) {
            disk.read(std::uint64_t(id)*bs, b.data(), b.size()); cache.put(id, b);
        }
        return b;
    }
    void write_new_block(std::uint32_t id, const Block& b) {
        // Allocation is staged in the transaction, so validate against bounds,
        // not the currently committed bitmap.
        if (id < layout.data_start || id >= layout.total) corrupt("bad staged block");
        try { disk.write(std::uint64_t(id)*bs, b.data(), b.size()); cache.put(id, b); }
        catch (...) { cache.invalidate(id); throw; }
    }
    struct Blocks { std::vector<std::uint32_t> data, index; };
    Blocks walk(const Node& node) {
        Blocks result;
        const auto count = blocks_for(node.size);
        std::set<std::uint32_t> seen;
        auto claim = [&](std::uint32_t id, bool index) {
            validate_block(id);
            if (!seen.insert(id).second) corrupt("block referenced twice within inode");
            (index ? result.index : result.data).push_back(id);
        };
        for (std::uint32_t i = 0; i < direct_count; ++i) {
            if (i < count) claim(node.direct[i], false);
            else if (node.direct[i]) corrupt("unused direct pointer is nonzero");
        }
        auto read_index = [&](std::uint32_t id, std::uint32_t needed, bool child_indices) {
            claim(id, true); const auto b = read_block(id);
            std::vector<std::uint32_t> children;
            for (std::uint32_t i = 0; i < fanout; ++i) {
                const auto child = u32(b.data()+4*i);
                if (i < needed) {
                    if (child_indices) children.push_back(child);
                    else claim(child, false);
                } else if (child) corrupt("unused indirect pointer is nonzero");
            }
            return children;
        };
        if (count > direct_count)
            read_index(node.single, std::min(count-direct_count, fanout), false);
        else if (node.single) corrupt("unexpected single-indirect block");
        if (count > direct_count + fanout) {
            auto remaining = count - direct_count - fanout;
            const auto children = read_index(node.doubly, (remaining+fanout-1)/fanout, true);
            for (auto child : children) {
                const auto n = std::min(remaining, fanout);
                read_index(child, n, false); remaining -= n;
            }
        } else if (node.doubly) corrupt("unexpected double-indirect block");
        return result;
    }
    Bytes read_contents(const Node& node) {
        if (node.size > std::uint64_t(layout.total-layout.data_start)*bs)
            corrupt("inode larger than data region");
        const auto blocks = walk(node);
        Bytes bytes(static_cast<std::size_t>(node.size));
        std::size_t offset = 0;
        for (auto id : blocks.data) {
            const auto b = read_block(id);
            const auto n = std::min<std::size_t>(bs, bytes.size()-offset);
            std::copy_n(b.data(), n, bytes.data()+offset); offset += n;
        }
        return bytes;
    }
    std::vector<DirRecord> directory(const Node& node) {
        if (node.type != NodeType::directory) throw FsError(ErrorCode::not_directory, "path is not a directory");
        if (node.size / dir_bytes >= layout.inodes) corrupt("directory contains too many entries");
        const auto bytes = read_contents(node);
        std::vector<DirRecord> result;
        std::set<std::string> names;
        for (std::size_t at = 0; at < bytes.size(); at += dir_bytes) {
            const auto* p = bytes.data()+at;
            const auto id = u32(p), type = u32(p+4), length = u32(p+8);
            if (!length || length > max_name_bytes || id >= layout.inodes || (type != 1 && type != 2))
                corrupt("invalid directory record");
            std::string name(reinterpret_cast<const char*>(p+16), length);
            try { validate_name(name); } catch (const FsError&) { corrupt("invalid directory name"); }
            if (!names.insert(name).second) corrupt("duplicate directory name");
            result.push_back({std::move(name), id, static_cast<NodeType>(type)});
        }
        return result;
    }
    std::uint32_t resolve(const std::vector<std::string>& parts, std::size_t count) {
        std::uint32_t id = 0;
        for (std::size_t i = 0; i < count; ++i) {
            const auto entries = directory(load_node(id));
            const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.name == parts[i]; });
            if (found == entries.end()) throw FsError(ErrorCode::not_found, "missing path component: " + parts[i]);
            const auto child = load_node(found->inode);
            if (child.type != found->type) corrupt("directory/inode type mismatch");
            id = found->inode;
        }
        return id;
    }
    struct Transaction {
        Impl& fs;
        Bytes imap, dmap;
        std::uint32_t next;
        std::map<std::uint32_t, RawNode> changes, originals;
        std::map<std::uint32_t, Block> block_changes, block_originals;
        explicit Transaction(Impl& f) : fs(f), imap(f.inode_map), dmap(f.data_map), next(f.layout.data_start) {}

        std::uint32_t allocate_inode() {
            for (std::uint32_t i = 1; i < fs.layout.inodes; ++i) {
                if (!bit(imap, i)) { set_bit(imap, i, true); return i; }
            }
            throw FsError(ErrorCode::no_space, "inode table is full");
        }
        std::vector<std::uint32_t> reserve(std::uint32_t count) {
            std::vector<std::uint32_t> ids;
            ids.reserve(count);
            while (ids.size() < count && next < fs.layout.total) {
                const auto candidate = next++;
                if (!bit(dmap, candidate)) { set_bit(dmap, candidate, true); ids.push_back(candidate); }
            }
            if (ids.size() != count) throw FsError(ErrorCode::no_space, "insufficient temporary free blocks for atomic write");
            return ids;
        }
        void set_node(std::uint32_t id, const RawNode& raw) {
            if (!originals.count(id)) originals.emplace(id, fs.raw_node(id));
            changes[id] = raw;
        }
        Node build(NodeType type, const Bytes& bytes) {
            if (bytes.size() > max_file_bytes) throw FsError(ErrorCode::file_too_large, "file exceeds index limit");
            const auto n = blocks_for(bytes.size());
            const auto double_data = n > direct_count+fanout ? n-direct_count-fanout : 0;
            const auto index_count = (n > direct_count ? 1U : 0U) +
                (double_data ? 1U + (double_data+fanout-1)/fanout : 0U);
            const auto ids = reserve(n + index_count); // all required blocks reserved before data writes
            Node node; node.type = type; node.size = bytes.size();
            for (std::uint32_t i = 0; i < n; ++i) {
                Block b{};
                const auto at = std::size_t(i)*bs;
                std::copy_n(bytes.data()+at, std::min<std::size_t>(bs, bytes.size()-at), b.data());
                fs.write_new_block(ids[i], b);
                if (i < direct_count) node.direct[i] = ids[i];
            }
            auto pointer_at = n;
            auto make_index = [&](std::uint32_t first, std::uint32_t count) {
                const auto id = ids[pointer_at++]; Block b{};
                for (std::uint32_t i = 0; i < count; ++i) put32(b.data()+4*i, ids[first+i]);
                fs.write_new_block(id, b); return id;
            };
            if (n > direct_count) node.single = make_index(direct_count, std::min(n-direct_count, fanout));
            if (double_data) {
                node.doubly = ids[pointer_at++]; Block top{};
                auto remaining = double_data, first = direct_count+fanout;
                std::uint32_t child = 0;
                while (remaining) {
                    const auto count = std::min(remaining, fanout);
                    put32(top.data()+4*child++, make_index(first, count));
                    remaining -= count; first += count;
                }
                fs.write_new_block(node.doubly, top);
            }
            return node;
        }
        void release(const Node& node) {
            const auto blocks = fs.walk(node);
            for (auto id : blocks.data) set_bit(dmap, id, false);
            for (auto id : blocks.index) set_bit(dmap, id, false);
        }
        void release_inode(std::uint32_t id, const Node& node) {
            release(node); set_bit(imap, id, false); set_node(id, RawNode{});
        }
        void stage_existing_block(std::uint32_t id, const Block& bytes) {
            if (!block_originals.count(id)) block_originals.emplace(id, fs.read_block(id));
            block_changes[id] = bytes;
        }
        Node shrink_directory(const Node& old, const Bytes& bytes) {
            // Deletion must remain possible even when the image is completely
            // full. Reuse the shrinking directory's existing blocks, recording
            // full undo copies in memory until commit has succeeded.
            const auto previous = fs.walk(old);
            const auto count = blocks_for(bytes.size());
            if (bytes.size() > old.size) corrupt("directory shrink would grow");
            Node node; node.type = NodeType::directory; node.size = bytes.size();
            for (std::uint32_t i = 0; i < count; ++i) {
                Block b{}; const auto offset = std::size_t(i)*bs;
                std::copy_n(bytes.data()+offset, std::min<std::size_t>(bs, bytes.size()-offset), b.data());
                stage_existing_block(previous.data[i], b);
                if (i < direct_count) node.direct[i] = previous.data[i];
            }
            std::size_t index = 0;
            auto rebuild_index = [&](std::uint32_t first, std::uint32_t n) {
                const auto id = previous.index.at(index++); Block b{};
                for (std::uint32_t i = 0; i < n; ++i) put32(b.data()+4*i, previous.data[first+i]);
                stage_existing_block(id, b); return id;
            };
            if (count > direct_count) node.single = rebuild_index(direct_count, std::min(count-direct_count, fanout));
            if (count > direct_count+fanout) {
                node.doubly = previous.index.at(index++); Block top{};
                auto remaining = count-direct_count-fanout, first = direct_count+fanout;
                std::uint32_t child = 0;
                while (remaining) {
                    const auto n = std::min(remaining, fanout);
                    put32(top.data()+4*child++, rebuild_index(first, n));
                    remaining -= n; first += n;
                }
                stage_existing_block(node.doubly, top);
            }
            for (std::size_t i = count; i < previous.data.size(); ++i) set_bit(dmap, previous.data[i], false);
            for (std::size_t i = index; i < previous.index.size(); ++i) set_bit(dmap, previous.index[i], false);
            return node;
        }
        void write_maps(const Bytes& inodes, const Bytes& data) {
            fs.disk.write(std::uint64_t(fs.layout.ib_start)*bs, inodes.data(), inodes.size());
            fs.disk.write(std::uint64_t(fs.layout.db_start)*bs, data.data(), data.size());
        }
        void commit(std::uint32_t parent) {
            Undo undo;
            undo.emplace(std::uint64_t(fs.layout.ib_start)*bs, fs.inode_map);
            undo.emplace(std::uint64_t(fs.layout.db_start)*bs, fs.data_map);
            for (const auto& [id, raw] : originals)
                undo.emplace(fs.inode_offset(id), Bytes(raw.begin(),raw.end()));
            for (const auto& [id, bytes] : block_originals)
                undo.emplace(std::uint64_t(id)*bs, Bytes(bytes.begin(),bytes.end()));
            try { fs.publish_undo(undo); }
            catch (...) {
                // Publication may have reached disk. Do not start another transaction.
                if (std::filesystem::exists(fs.journal)) fs.healthy=false;
                throw;
            }
            crash_checkpoint("journal");
            try {
                for (const auto& [id, bytes] : block_changes) {
                    fs.disk.write(std::uint64_t(id)*bs, bytes.data(), bytes.size());
                    fs.cache.put(id, bytes);
                }
                fs.disk.sync();
                write_maps(imap, dmap);
                crash_checkpoint("bitmap");
                for (const auto& [id, raw] : changes)
                    if (id != parent) fs.disk.write(fs.inode_offset(id), raw.data(), raw.size());
                const auto& raw = changes.at(parent);
                fs.disk.write(fs.inode_offset(parent), raw.data(), raw.size());
                fs.disk.sync();
                crash_checkpoint("image_synced");
            } catch (...) {
                const auto failure = std::current_exception();
                try {
                    for (const auto& [id, bytes] : block_originals) {
                        fs.disk.write(std::uint64_t(id)*bs, bytes.data(), bytes.size());
                        fs.cache.put(id, bytes);
                    }
                    for (const auto& [id, raw] : originals)
                        fs.disk.write(fs.inode_offset(id), raw.data(), raw.size());
                    write_maps(fs.inode_map, fs.data_map); fs.disk.sync();
                    fs.clear_undo();
                } catch (...) {
                    fs.healthy = false;
                    throw FsError(ErrorCode::io_error, "commit and rollback both failed; image needs inspection");
                }
                std::rethrow_exception(failure);
            }
            try { fs.clear_undo(); }
            catch (...) { fs.healthy=false; throw; }
            crash_checkpoint("committed");
            fs.inode_map.swap(imap); fs.data_map.swap(dmap);
        }
    };

    void create_or_replace(const std::string& path, const Bytes& bytes, NodeType type) {
        ensure_open(true);
        const auto parts = split_path(path);
        if (parts.empty()) throw FsError(ErrorCode::invalid_argument, "cannot replace root");
        const auto parent_id = resolve(parts, parts.size()-1);
        const auto parent = load_node(parent_id);
        auto entries = directory(parent);
        const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.name == parts.back(); });
        const bool exists = found != entries.end();
        if (exists && type == NodeType::directory) throw FsError(ErrorCode::already_exists, "directory already exists");
        if (exists && found->type == NodeType::directory) throw FsError(ErrorCode::is_directory, "cannot overwrite directory");
        Transaction tx(*this);
        const auto new_id = tx.allocate_inode();
        const auto new_node = tx.build(type, bytes);
        tx.set_node(new_id, encode_node(new_node));
        if (exists) {
            const auto old_id = found->inode;
            const auto old_node = load_node(old_id);
            if (old_node.type != found->type) corrupt("directory/inode type mismatch");
            *found = {parts.back(), new_id, type};
            // Do not release old blocks until ALL replacements are allocated.
            const auto new_parent = tx.build(NodeType::directory, encode_dir(entries));
            tx.set_node(parent_id, encode_node(new_parent));
            tx.release_inode(old_id, old_node);
        } else {
            entries.push_back({parts.back(), new_id, type});
            const auto new_parent = tx.build(NodeType::directory, encode_dir(entries));
            tx.set_node(parent_id, encode_node(new_parent));
        }
        tx.release(parent);
        tx.commit(parent_id);
    }

    CheckReport check_internal() {
        ensure_open();
        CheckReport report;
        std::set<std::uint32_t> allocated_blocks;
        for (std::uint32_t i = 0; i < layout.data_start; ++i) allocated_blocks.insert(i);
        for (std::uint32_t i = 0; i < layout.inodes; ++i) {
            try {
                if (!bit(inode_map, i)) {
                    if (raw_node(i) != RawNode{}) report.issues.push_back("nonzero free inode " + std::to_string(i));
                    continue;
                }
                const auto blocks = walk(load_node(i));
                for (const auto* group : {&blocks.data, &blocks.index})
                    for (auto id : *group)
                        if (!allocated_blocks.insert(id).second)
                            report.issues.push_back("shared block " + std::to_string(id));
            } catch (const FsError& e) { report.issues.push_back("inode " + std::to_string(i) + ": " + e.what()); }
        }
        std::set<std::uint32_t> reachable;
        std::vector<std::uint32_t> pending{0};
        while (!pending.empty()) {
            const auto id = pending.back(); pending.pop_back();
            if (!reachable.insert(id).second) {
                report.issues.push_back("cycle or multiple links at inode " + std::to_string(id)); continue;
            }
            try {
                const auto node = load_node(id);
                if (node.type == NodeType::directory) {
                    for (const auto& entry : directory(node)) {
                        if (load_node(entry.inode).type != entry.type)
                            report.issues.push_back("directory type mismatch at " + entry.name);
                        pending.push_back(entry.inode);
                    }
                }
            } catch (const FsError& e) { report.issues.push_back(e.what()); }
        }
        for (std::uint32_t i = 0; i < layout.inodes; ++i)
            if (bit(inode_map, i) != (reachable.count(i) != 0))
                report.issues.push_back("inode bitmap/reachability mismatch " + std::to_string(i));
        for (std::uint32_t i = 0; i < layout.total; ++i)
            if (bit(data_map, i) != (allocated_blocks.count(i) != 0))
                report.issues.push_back("block bitmap/reference mismatch " + std::to_string(i));
        return report;
    }
};

void FileSystem::format(const std::string& image, FormatOptions options) {
    const auto l = layout_for(options);
    auto pending = std::filesystem::weakly_canonical(std::filesystem::u8path(image));
    pending += ".undo";
    if (std::filesystem::exists(pending))
        throw FsError(ErrorCode::busy, "pending undo journal; recover its original image first");
    detail::Disk disk(image, true);
    disk.resize(l.capacity);
    const auto super = encode_super(l);
    disk.write(0, super.data(), super.size());
    Bytes imap(std::size_t(l.ib_blocks)*bs, 0), dmap(std::size_t(l.db_blocks)*bs, 0);
    set_bit(imap, 0, true);
    for (std::uint32_t i = 0; i < l.data_start; ++i) set_bit(dmap, i, true);
    disk.write(std::uint64_t(l.ib_start)*bs, imap.data(), imap.size());
    disk.write(std::uint64_t(l.db_start)*bs, dmap.data(), dmap.size());
    Block zero{};
    for (std::uint32_t i = 0; i < l.it_blocks; ++i)
        disk.write(std::uint64_t(l.it_start+i)*bs, zero.data(), zero.size());
    Node root; root.type = NodeType::directory;
    const auto raw = encode_node(root);
    disk.write(std::uint64_t(l.it_start)*bs, raw.data(), raw.size());
    disk.sync();
}

FileSystem::FileSystem(const std::string& image, MountOptions options)
    : impl_(std::make_unique<Impl>(image, options)) {}
FileSystem::~FileSystem() { try { close(); } catch (...) {} }

void FileSystem::mkdir(const std::string& path) {
    std::lock_guard<std::mutex> guard(impl_->mutex);
    impl_->create_or_replace(path, {}, NodeType::directory);
}
void FileSystem::write_atomic(const std::string& path, const Bytes& contents) {
    std::lock_guard<std::mutex> guard(impl_->mutex);
    impl_->create_or_replace(path, contents, NodeType::file);
}
Bytes FileSystem::read(const std::string& path) {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open();
    const auto parts = split_path(path);
    const auto node = impl_->load_node(impl_->resolve(parts, parts.size()));
    if (node.type != NodeType::file) throw FsError(ErrorCode::is_directory, "cannot read directory as file");
    return impl_->read_contents(node);
}
std::vector<DirectoryEntry> FileSystem::list(const std::string& path) {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open();
    const auto parts = split_path(path);
    const auto entries = impl_->directory(impl_->load_node(impl_->resolve(parts, parts.size())));
    std::vector<DirectoryEntry> result;
    for (const auto& e : entries) {
        const auto node = impl_->load_node(e.inode);
        if (node.type != e.type) corrupt("directory/inode type mismatch");
        result.push_back({e.name, e.inode, e.type, node.size});
    }
    return result;
}
void FileSystem::remove(const std::string& path) {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open(true);
    const auto parts = split_path(path);
    if (parts.empty()) throw FsError(ErrorCode::invalid_argument, "cannot remove root");
    const auto parent_id = impl_->resolve(parts, parts.size()-1);
    const auto parent = impl_->load_node(parent_id);
    auto entries = impl_->directory(parent);
    const auto found = std::find_if(entries.begin(), entries.end(), [&](const auto& e) { return e.name == parts.back(); });
    if (found == entries.end()) throw FsError(ErrorCode::not_found, "path does not exist");
    const auto id = found->inode;
    const auto node = impl_->load_node(id);
    if (node.type != found->type) corrupt("directory/inode type mismatch");
    if (node.type == NodeType::directory && !impl_->directory(node).empty())
        throw FsError(ErrorCode::directory_not_empty, "remove children first");
    entries.erase(found);
    Impl::Transaction tx(*impl_);
    const auto new_parent = tx.shrink_directory(parent, encode_dir(entries));
    tx.set_node(parent_id, encode_node(new_parent));
    tx.release_inode(id, node); tx.commit(parent_id);
}
void FileSystem::sync() {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open();
    if (!impl_->read_only) impl_->disk.sync();
}
void FileSystem::close() {
    if (!impl_) return;
    std::lock_guard<std::mutex> guard(impl_->mutex);
    if (impl_->closed) return;
    try { if (!impl_->read_only) impl_->disk.sync(); }
    catch (...) { impl_->disk.close(); impl_->closed = true; throw; }
    impl_->disk.close(); impl_->closed = true;
}
StorageStats FileSystem::stats() {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open();
    std::uint32_t free_blocks = 0, free_inodes = 0;
    for (auto i = impl_->layout.data_start; i < impl_->layout.total; ++i)
        if (!bit(impl_->data_map, i)) ++free_blocks;
    for (std::uint32_t i = 0; i < impl_->layout.inodes; ++i)
        if (!bit(impl_->inode_map, i)) ++free_inodes;
    return {impl_->layout.capacity, bs, impl_->layout.total-impl_->layout.data_start,
            free_blocks, impl_->layout.inodes, free_inodes, max_file_bytes, impl_->cache.stats()};
}
CheckReport FileSystem::check() {
    std::lock_guard<std::mutex> guard(impl_->mutex); return impl_->check_internal();
}
void FileSystem::set_cache_capacity(std::size_t blocks) {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open(); impl_->cache.reset(blocks);
}
void FileSystem::reset_cache_stats() {
    std::lock_guard<std::mutex> guard(impl_->mutex); impl_->ensure_open(); impl_->cache.reset_stats();
}
ImageInfo FileSystem::inspect_image(const std::string& image) {
    FileSystem fs(image, {0, true});
    std::lock_guard<std::mutex> guard(fs.impl_->mutex);
    const auto report = fs.impl_->check_internal();
    if (!report.ok()) corrupt("offline verification failed: " + report.issues.front());
    detail::Sha256 hash;
    Bytes buffer(1024 * 1024);
    const auto length = fs.impl_->layout.capacity;
    for (std::uint64_t offset = 0; offset < length;) {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(buffer.size(), length-offset));
        fs.impl_->disk.read(offset, buffer.data(), n); hash.update(buffer.data(), n); offset += n;
    }
    return {1, bs, fs.impl_->layout.inodes, length, hash.finish()};
}

} // namespace oslab::fs
