#pragma once
#include "common/filesystem.hpp"
#include <string>

namespace oslab::fs::detail {
#ifdef OSLAB_FS_TESTING
namespace testing {
void fail_write_after(std::size_t successful_calls);
void fail_sync_after(std::size_t successful_calls);
void clear_faults();
}
#endif
class Disk {
public:
    Disk(const std::string& path, bool create, bool read_only = false);
    ~Disk();
    Disk(const Disk&) = delete;
    Disk& operator=(const Disk&) = delete;
    void read(std::uint64_t offset, void* data, std::size_t length);
    void write(std::uint64_t offset, const void* data, std::size_t length);
    std::uint64_t size();
    void resize(std::uint64_t bytes);
    void sync();
    void close() noexcept;
private:
#ifdef _WIN32
    void* handle_;
#else
    int fd_;
#endif
};
} // namespace oslab::fs::detail

