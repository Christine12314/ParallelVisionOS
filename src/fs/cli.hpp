#pragma once
#include "common/filesystem.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shellapi.h>
#endif

namespace oslab::fs::cli {
// The public API takes UTF-8 paths. Windows' narrow main(argv) uses the active
// code page, so reconstruct UTF-8 arguments from the original wide command line.
class Arguments {
    std::vector<std::string> strings_;
    std::vector<char*> pointers_;
public:
    Arguments(int count, char** values) {
#ifdef _WIN32
        (void)count; (void)values;
        int wide_count = 0;
        auto** wide = CommandLineToArgvW(GetCommandLineW(), &wide_count);
        if (!wide) throw FsError(ErrorCode::io_error, "cannot decode Windows command line");
        try {
            for (int i = 0; i < wide_count; ++i) {
                const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, nullptr, 0, nullptr, nullptr);
                if (!n) throw FsError(ErrorCode::invalid_argument, "invalid Unicode argument");
                std::string s(static_cast<std::size_t>(n), '\0');
                if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide[i], -1, s.data(), n, nullptr, nullptr))
                    throw FsError(ErrorCode::invalid_argument, "cannot convert Unicode argument");
                s.pop_back(); strings_.push_back(std::move(s));
            }
        } catch (...) { LocalFree(wide); throw; }
        LocalFree(wide);
#else
        for (int i = 0; i < count; ++i) strings_.emplace_back(values[i]);
#endif
        for (auto& s : strings_) pointers_.push_back(s.data());
    }
    int count() const { return static_cast<int>(pointers_.size()); }
    char** values() { return pointers_.data(); }
};
inline std::uint64_t number(const std::string& text) {
    if (text.empty() || text.find_first_not_of("0123456789") != std::string::npos)
        throw FsError(ErrorCode::invalid_argument, "expected unsigned decimal number");
    try {
        std::size_t consumed = 0;
        const auto value = std::stoull(text, &consumed);
        if (consumed == text.size()) return value;
    } catch (const std::exception&) {}
    throw FsError(ErrorCode::invalid_argument, "number out of range");
}
inline Bytes load(const std::string& path) {
    std::ifstream in(std::filesystem::u8path(path), std::ios::binary | std::ios::ate);
    if (!in) throw FsError(ErrorCode::io_error, "cannot open host input file");
    const auto length = in.tellg();
    if (length < 0 || static_cast<std::uint64_t>(length) > FileSystem::max_file_bytes)
        throw FsError(ErrorCode::file_too_large, "host file too large");
    Bytes bytes(static_cast<std::size_t>(length)); in.seekg(0);
    if (!bytes.empty() && !in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size())))
        throw FsError(ErrorCode::io_error, "cannot read complete host file");
    return bytes;
}
inline void save(const std::string& path, const Bytes& bytes) {
    std::ofstream out(std::filesystem::u8path(path), std::ios::binary | std::ios::trunc);
    if (!out) throw FsError(ErrorCode::io_error, "cannot open host output file");
    if (!bytes.empty()) out.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    out.close();
    if (!out) throw FsError(ErrorCode::io_error, "cannot write complete host file");
}
} // namespace oslab::fs::cli

