#pragma once

#include "parallelvision/worker.hpp"
#include <array>

namespace pv::ipc {

enum class Kind : std::uint32_t { ready = 1, task = 2, result = 3 };
inline constexpr int worker_socket = 3;
inline constexpr std::size_t header_size = 36;
inline constexpr std::size_t max_payload = (tile_side + 2) * (tile_side + 2) * 3 + 12;

struct Frame {
    Kind kind;
    Attempt attempt;
    Bytes payload;
};

enum class ReadStatus { frame, pending, closed };

class Reader {
public:
    ReadStatus read(int fd, Frame& frame);

private:
    std::array<std::uint8_t, header_size> header_{};
    std::size_t header_used_ = 0;
    Bytes payload_;
    std::size_t payload_used_ = 0;
};

Bytes encode(Kind kind, Attempt attempt, const Bytes& payload);
bool send_bytes(int fd, const Bytes& bytes, std::size_t& offset);
Bytes task_frame(const TileTask& task);
TileTask parse_task(Frame frame);
Bytes result_frame(Attempt attempt, const Image& image);
Image parse_result(Frame frame);
void validate_task(const TileTask& task);
Image compute_tile(const TileTask& task);

} // namespace pv::ipc
