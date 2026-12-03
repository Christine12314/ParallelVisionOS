#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace oslab::fs::detail {
class Sha256 {
public:
    void update(const std::uint8_t* bytes, std::size_t length);
    std::string finish();
private:
    void transform();
    std::array<std::uint32_t, 8> state_{{0x6a09e667, 0xbb67ae85, 0x3c6ef372,
        0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19}};
    std::array<std::uint8_t, 64> buffer_{};
    std::size_t used_ = 0;
    std::uint64_t count_ = 0;
};
} // namespace oslab::fs::detail

