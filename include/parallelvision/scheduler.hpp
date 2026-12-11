#pragma once

#include "parallelvision/worker.hpp"

#include <deque>
#include <map>
#include <string>

namespace pv {

enum class Priority { normal, high };
enum class Policy { priority, fcfs, sjf, aging };
enum class TileState { ready, running, committing, committed, failed };

struct AttemptRecord {
    Attempt id;
    pid_t pid;
    Clock::time_point enqueued;
    Clock::time_point dispatched;
    std::optional<Clock::time_point> ended;
    std::string outcome;
};

struct ScheduledTile {
    TileRect rect;
    TileState state = TileState::ready;
    std::uint64_t attempt = 0;
    std::vector<AttemptRecord> history;
};

struct ScheduledJob {
    Priority priority;
    Operation operation;
    Clock::time_point submitted;
    std::size_t committed = 0;
    std::vector<ScheduledTile> tiles;
    std::string failure;
};

struct WaitingTile {
    Attempt attempt;
    std::chrono::milliseconds waited;
    Priority original_priority;
    Priority effective_priority;
};

struct RecoveredTile {
    bool committed;
    std::uint64_t last_attempt;
};

// All methods are called by the owning event loop.
class Scheduler {
public:
    explicit Scheduler(Policy policy = Policy::priority, std::chrono::milliseconds aging_after = std::chrono::seconds(2));
    void submit(std::uint64_t job, Priority priority, Operation operation,
                int width, int height, Clock::time_point now);
    void fail_job(std::uint64_t job, std::string reason, Clock::time_point now);
    void restore_job(std::uint64_t job, Priority priority, Operation operation,
                     const std::vector<TileRect>& rects, const std::vector<bool>& committed,
                     std::string failure, Clock::time_point now);
    // Call only with verified recovery data. Missing tiles enter the original priority queue.
    void resume_job(std::uint64_t job, Priority priority, Operation operation,
                    const std::vector<TileRect>& rects, const std::vector<RecoveredTile>& recovered,
                    Clock::time_point now);
    std::optional<Attempt> next(Clock::time_point now) const;
    void dispatched(Attempt id, pid_t pid, Clock::time_point selected, Clock::time_point now);
    bool begin_commit(const TileResult& result);
    bool committed(Attempt id, Clock::time_point now);
    bool retry(Attempt id, pid_t pid, Clock::time_point now, std::string reason);

    const std::map<std::uint64_t, ScheduledJob>& jobs() const { return jobs_; }
    Policy policy() const { return policy_; }
    auto aging_after() const { return aging_after_; }
    std::vector<WaitingTile> waiting_tiles(Clock::time_point now) const;
    std::vector<Attempt> ready_order(Clock::time_point now) const;
    std::size_t ready_count() const { return high_.size() + normal_.size(); }

private:
    struct Ready {
        std::uint64_t job;
        std::uint64_t tile;
        std::uint64_t sequence;
        std::uint64_t cost;
        Clock::time_point enqueued;
    };

    ScheduledTile* find(Attempt id);
    void insert_ready_job(std::uint64_t id, ScheduledJob job, Clock::time_point now);
    void enqueue(std::uint64_t job, std::uint64_t tile, Clock::time_point now);
    Priority effective_priority(const Ready& entry, Clock::time_point now) const;
    std::vector<const Ready*> ordered_entries(Clock::time_point now) const;
    bool before(const Ready& left, const Ready& right, Clock::time_point now) const;
    const Ready* front(Clock::time_point now) const;
    Attempt candidate(const Ready& entry) const;

    Policy policy_;
    std::chrono::milliseconds aging_after_;
    std::uint64_t sequence_ = 0;
    std::map<std::uint64_t, ScheduledJob> jobs_;
    std::deque<Ready> high_, normal_;
};

} // namespace pv
