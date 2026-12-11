#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <vector>
#include <sys/types.h>

namespace pv {

using Bytes = std::vector<std::uint8_t>;
using Clock = std::chrono::steady_clock;
inline constexpr int tile_side = 256;
inline constexpr int max_image_side = 16384;
inline constexpr std::size_t max_image_pixels = 32 * 1024 * 1024;

enum class Operation : std::uint32_t { gray = 1, invert = 2, blur = 3 };

struct TileRect {
    int x, y, width, height;
};

struct Attempt {
    std::uint64_t job_id, tile_id, attempt_id;
    bool operator==(const Attempt& other) const noexcept {
        return job_id == other.job_id && tile_id == other.tile_id &&
               attempt_id == other.attempt_id;
    }
};

struct Image {
    int width, height, channels;
    Bytes pixels;
};

struct TileTask {
    Attempt attempt;
    TileRect rect;
    Operation operation;
    Bytes bgr; // tightly packed; blur adds a one-pixel halo on all four sides
};

struct TileResult {
    Attempt attempt;
    pid_t pid;
    Image image; // core pixels only
};

Image decode_image(const Bytes& encoded);
Bytes encode_png(const Image& image);
Image serial_image(const Image& image, Operation operation);
std::vector<TileRect> split_image(int width, int height);
TileTask make_tile(const Image& image, TileRect rect, Attempt attempt, Operation operation);
Image assemble_image(int width, int height, Operation operation,
                     const std::vector<Image>& committed_tiles);
int result_channels(Operation operation);

struct WorkerState {
    pid_t pid;
    std::optional<Attempt> assignment;
    bool ready;
    bool stopping;
};

enum class ExitReason { process_exit, ipc_error, terminated, scaled_down };

struct WorkerExit {
    pid_t pid;
    std::optional<Attempt> assignment;
    ExitReason reason;
    int wait_status; // raw waitpid status
};

struct PoolSizeChange {
    Clock::time_point time;
    std::size_t current;
    std::size_t target;
    const char* reason;
    std::size_t queued_tiles;
};

struct PoolEvents {
    std::vector<TileResult> results;
    std::vector<WorkerExit> exits;
};

struct DynamicPolicy {
    std::size_t maximum = 0; // zero selects the CPU-based cap (4 to 8)
    std::size_t samples = 2;
    std::chrono::milliseconds period{20};
    std::chrono::milliseconds cooldown{200}; // minimum time between capacity changes
    std::chrono::milliseconds idle_timeout{1000}; // keep warm workers across short gaps
    std::chrono::milliseconds minimum_backlog{100}; // estimated queue drain time to justify launch
};

// All operations are owned by a single parent event loop.
class WorkerPool {
public:
    explicit WorkerPool(std::filesystem::path worker_executable, std::size_t count = 4,
                        std::chrono::milliseconds worker_delay = {});
    ~WorkerPool();
    WorkerPool(const WorkerPool&) = delete;
    WorkerPool& operator=(const WorkerPool&) = delete;

    std::vector<WorkerState> snapshot() const;
    bool dispatch(pid_t pid, const TileTask& task);
    PoolEvents poll_once(std::chrono::milliseconds timeout);
    bool terminate_worker(pid_t pid); // registered busy workers only
    pid_t spawn_worker(); // explicit replacement by the recovery controller
    std::size_t target_count() const noexcept;
    const std::vector<PoolSizeChange>& size_history() const noexcept;
    bool dynamic_enabled() const noexcept;
    void enable_dynamic(DynamicPolicy policy = {});
    void sample_load(std::size_t queued_tiles, Clock::time_point now = Clock::now());

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pv
