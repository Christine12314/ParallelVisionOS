#include "disk.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <limits>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace oslab::fs::detail {
#ifdef OSLAB_FS_TESTING
namespace testing {
thread_local std::int64_t writes_left = -1, syncs_left = -1;
void fail_write_after(std::size_t n) { writes_left = static_cast<std::int64_t>(n); }
void fail_sync_after(std::size_t n) { syncs_left = static_cast<std::int64_t>(n); }
void clear_faults() { writes_left = -1; syncs_left = -1; }
void maybe_fail(std::int64_t& remaining) {
    if (remaining < 0) return;
    if (remaining-- == 0) {
        remaining = -1;
        throw FsError(ErrorCode::io_error, "injected one-shot disk I/O failure (test build)");
    }
}
}
#endif
namespace {
[[noreturn]] void io_fail(const std::string& action) {
#ifdef _WIN32
    throw FsError(ErrorCode::io_error, action + " (Windows error " +
                  std::to_string(GetLastError()) + ")");
#else
    throw FsError(ErrorCode::io_error, action + ": " + std::strerror(errno));
#endif
}
}

Disk::Disk(const std::string& path, bool create, bool read_only) {
#ifdef _WIN32
    const int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, nullptr, 0);
    if (!n) io_fail("invalid UTF-8 image path");
    std::wstring wide(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, path.c_str(), -1, wide.data(), n);
    handle_ = CreateFileW(wide.c_str(), GENERIC_READ | (read_only ? 0 : GENERIC_WRITE),
                          0, nullptr, create ? CREATE_NEW : OPEN_EXISTING,
                          FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle_ == INVALID_HANDLE_VALUE) {
        const auto e = GetLastError();
        if (e == ERROR_SHARING_VIOLATION || e == ERROR_LOCK_VIOLATION)
            throw FsError(ErrorCode::busy, "image already mounted");
        if (create && (e == ERROR_FILE_EXISTS || e == ERROR_ALREADY_EXISTS))
            throw FsError(ErrorCode::already_exists, "image already exists");
        io_fail("open image");
    }
#else
    fd_ = ::open(path.c_str(), (read_only ? O_RDONLY : O_RDWR) | O_CLOEXEC |
                 (create ? O_CREAT | O_EXCL : 0), 0600);
    if (fd_ < 0) {
        if (create && errno == EEXIST)
            throw FsError(ErrorCode::already_exists, "image already exists");
        io_fail("open image");
    }
    if (::flock(fd_, LOCK_EX | LOCK_NB) < 0) {
        const int saved = errno;
        ::close(fd_);
        fd_ = -1;
        if (saved == EWOULDBLOCK || saved == EAGAIN)
            throw FsError(ErrorCode::busy, "image already mounted");
        errno = saved;
        io_fail("lock image");
    }
#endif
}

Disk::~Disk() { close(); }

void Disk::close() noexcept {
#ifdef _WIN32
    if (handle_ != INVALID_HANDLE_VALUE) { CloseHandle(handle_); handle_ = INVALID_HANDLE_VALUE; }
#else
    if (fd_ >= 0) { ::close(fd_); fd_ = -1; }
#endif
}

void Disk::read(std::uint64_t offset, void* data, std::size_t length) {
    auto* p = static_cast<std::uint8_t*>(data);
    while (length) {
        const auto chunk = std::min<std::size_t>(length, 1024 * 1024);
#ifdef _WIN32
        LARGE_INTEGER at; at.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN)) io_fail("seek for read");
        DWORD done = 0;
        if (!ReadFile(handle_, p, static_cast<DWORD>(chunk), &done, nullptr)) io_fail("read image");
#else
        const auto done = ::pread(fd_, p, chunk, static_cast<off_t>(offset));
        if (done < 0) { if (errno == EINTR) continue; io_fail("pread image"); }
#endif
        if (done == 0) throw FsError(ErrorCode::io_error, "unexpected EOF in image");
        const auto count = static_cast<std::size_t>(done);
        offset += count; p += count; length -= count;
    }
}

void Disk::write(std::uint64_t offset, const void* data, std::size_t length) {
#ifdef OSLAB_FS_TESTING
    testing::maybe_fail(testing::writes_left);
#endif
    const auto* p = static_cast<const std::uint8_t*>(data);
    while (length) {
        const auto chunk = std::min<std::size_t>(length, 1024 * 1024);
#ifdef _WIN32
        LARGE_INTEGER at; at.QuadPart = static_cast<LONGLONG>(offset);
        if (!SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN)) io_fail("seek for write");
        DWORD done = 0;
        if (!WriteFile(handle_, p, static_cast<DWORD>(chunk), &done, nullptr)) io_fail("write image");
#else
        const auto done = ::pwrite(fd_, p, chunk, static_cast<off_t>(offset));
        if (done < 0) { if (errno == EINTR) continue; io_fail("pwrite image"); }
#endif
        if (done == 0) throw FsError(ErrorCode::io_error, "zero-length image write");
        const auto count = static_cast<std::size_t>(done);
        offset += count; p += count; length -= count;
    }
}

std::uint64_t Disk::size() {
#ifdef _WIN32
    LARGE_INTEGER value;
    if (!GetFileSizeEx(handle_, &value)) io_fail("get image size");
    return static_cast<std::uint64_t>(value.QuadPart);
#else
    struct stat st{};
    if (::fstat(fd_, &st) < 0) io_fail("stat image");
    return static_cast<std::uint64_t>(st.st_size);
#endif
}

void Disk::resize(std::uint64_t bytes) {
#ifdef _WIN32
    LARGE_INTEGER at; at.QuadPart = static_cast<LONGLONG>(bytes);
    if (!SetFilePointerEx(handle_, at, nullptr, FILE_BEGIN) || !SetEndOfFile(handle_))
        io_fail("resize image");
#else
    if (::ftruncate(fd_, static_cast<off_t>(bytes)) < 0) io_fail("resize image");
#endif
}

void Disk::sync() {
#ifdef OSLAB_FS_TESTING
    testing::maybe_fail(testing::syncs_left);
#endif
#ifdef _WIN32
    if (!FlushFileBuffers(handle_)) io_fail("sync image");
#else
    int result;
    do { result = ::fsync(fd_); } while (result < 0 && errno == EINTR);
    if (result < 0) io_fail("fsync image");
#endif
}
} // namespace oslab::fs::detail

