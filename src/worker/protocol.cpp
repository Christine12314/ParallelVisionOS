#include "protocol.hpp"

#include <algorithm>
#include <cerrno>
#include <stdexcept>
#include <system_error>
#include <sys/socket.h>

namespace pv::ipc {
namespace {
constexpr std::uint32_t magic = 0x50560100; // PV, protocol version 1.0

void put(Bytes& out, std::uint64_t value, unsigned size) {
    for (unsigned i = size; i > 0; --i)
        out.push_back(static_cast<std::uint8_t>(value >> (8 * (i - 1))));
}

std::uint64_t get(const std::uint8_t* data, unsigned size) {
    std::uint64_t value = 0;
    for (unsigned i = 0; i < size; ++i)
        value = (value << 8) | data[i];
    return value;
}

ReadStatus receive(int fd, std::uint8_t* data, std::size_t size, std::size_t& used) {
    while (used < size) {
        const auto n = recv(fd, data + used, size - used, 0);
        if (n > 0) {
            used += static_cast<std::size_t>(n);
        } else if (n == 0) {
            return ReadStatus::closed;
        } else if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return ReadStatus::pending;
        } else if (errno != EINTR) {
            throw std::system_error(errno, std::generic_category(), "recv");
        }
    }
    return ReadStatus::frame;
}

void dimensions(int width, int height) {
    if (std::min(width, height) < 1 || std::max(width, height) > tile_side)
        throw std::invalid_argument("unsupported tile dimensions");
}

int dimension(const std::uint8_t* data) {
    const auto value = get(data, 4);
    if (value < 1 || value > tile_side)
        throw std::invalid_argument("unsupported tile dimension");
    return static_cast<int>(value);
}
} // namespace

ReadStatus Reader::read(int fd, Frame& frame) {
    auto status = receive(fd, header_.data(), header_.size(), header_used_);
    if (status == ReadStatus::closed && header_used_ != 0)
        throw std::runtime_error("truncated IPC header");
    if (status != ReadStatus::frame)
        return status;

    const auto* data = header_.data();
    const auto kind = get(data + 4, 4);
    const auto length = get(data + 8, 4);
    if (get(data, 4) != magic || kind < 1 || kind > 3 || length > max_payload)
        throw std::runtime_error("invalid IPC frame header");
    payload_.resize(static_cast<std::size_t>(length));
    status = receive(fd, payload_.data(), payload_.size(), payload_used_);
    if (status == ReadStatus::closed)
        throw std::runtime_error("truncated IPC payload");
    if (status == ReadStatus::pending)
        return status;

    frame = {static_cast<Kind>(kind), {get(data + 12, 8), get(data + 20, 8),
                                     get(data + 28, 8)}, std::move(payload_)};
    header_used_ = payload_used_ = 0;
    return ReadStatus::frame;
}

Bytes encode(Kind kind, Attempt attempt, const Bytes& payload) {
    if (payload.size() > max_payload)
        throw std::invalid_argument("IPC payload exceeds limit");
    Bytes bytes;
    bytes.reserve(header_size + payload.size());
    put(bytes, magic, 4);
    put(bytes, static_cast<std::uint32_t>(kind), 4);
    put(bytes, payload.size(), 4);
    put(bytes, attempt.job_id, 8);
    put(bytes, attempt.tile_id, 8);
    put(bytes, attempt.attempt_id, 8);
    bytes.insert(bytes.end(), payload.begin(), payload.end());
    return bytes;
}

bool send_bytes(int fd, const Bytes& bytes, std::size_t& offset) {
    while (offset < bytes.size()) {
        const auto n = send(fd, bytes.data() + offset, bytes.size() - offset, MSG_NOSIGNAL);
        if (n > 0) {
            offset += static_cast<std::size_t>(n);
        } else if (n == -1 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return false;
        } else if (n == 0 || errno != EINTR) {
            throw std::system_error(n == 0 ? EPIPE : errno, std::generic_category(), "send");
        }
    }
    return true;
}

void validate_task(const TileTask& task) {
    dimensions(task.rect.width, task.rect.height);
    result_channels(task.operation);
    const int halo = task.operation == Operation::blur ? 2 : 0;
    const auto size = static_cast<std::size_t>((task.rect.width + halo) *
                                               (task.rect.height + halo) * 3);
    if (!task.attempt.job_id || !task.attempt.tile_id || !task.attempt.attempt_id ||
        task.bgr.size() != size)
        throw std::invalid_argument("invalid task identity or pixel count");
}

Bytes task_frame(const TileTask& task) {
    validate_task(task);
    Bytes payload;
    payload.reserve(12 + task.bgr.size());
    put(payload, static_cast<std::uint32_t>(task.operation), 4);
    put(payload, task.rect.width, 4);
    put(payload, task.rect.height, 4);
    payload.insert(payload.end(), task.bgr.begin(), task.bgr.end());
    return encode(Kind::task, task.attempt, payload);
}

TileTask parse_task(Frame frame) {
    if (frame.kind != Kind::task || frame.payload.size() < 12)
        throw std::invalid_argument("invalid task frame");
    const auto* data = frame.payload.data();
    TileTask task{frame.attempt, {0, 0, dimension(data + 4), dimension(data + 8)},
                  static_cast<Operation>(get(data, 4)), {}};
    frame.payload.erase(frame.payload.begin(), frame.payload.begin() + 12);
    task.bgr = std::move(frame.payload);
    validate_task(task);
    return task;
}

Bytes result_frame(Attempt attempt, const Image& image) {
    dimensions(image.width, image.height);
    if ((image.channels != 1 && image.channels != 3) ||
        image.pixels.size() != static_cast<std::size_t>(image.width * image.height * image.channels))
        throw std::invalid_argument("invalid result image");
    Bytes payload;
    payload.reserve(12 + image.pixels.size());
    put(payload, image.width, 4);
    put(payload, image.height, 4);
    put(payload, image.channels, 4);
    payload.insert(payload.end(), image.pixels.begin(), image.pixels.end());
    return encode(Kind::result, attempt, payload);
}

Image parse_result(Frame frame) {
    if (frame.kind != Kind::result || frame.payload.size() < 12)
        throw std::invalid_argument("invalid result frame");
    const auto* data = frame.payload.data();
    Image image{dimension(data), dimension(data + 4), static_cast<int>(get(data + 8, 4)), {}};
    if ((image.channels != 1 && image.channels != 3) ||
        frame.payload.size() - 12 !=
            static_cast<std::size_t>(image.width * image.height * image.channels))
        throw std::invalid_argument("invalid result pixel count");
    frame.payload.erase(frame.payload.begin(), frame.payload.begin() + 12);
    image.pixels = std::move(frame.payload);
    return image;
}
} // namespace pv::ipc
