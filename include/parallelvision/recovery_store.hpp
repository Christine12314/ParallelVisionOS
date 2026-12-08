#pragma once

#include "parallelvision/scheduler.hpp"
#include "parallelvision/storage.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <sys/types.h>
#include <vector>

namespace pv::recovery {

using WallClock = std::chrono::system_clock;

struct DurableAttemptRecord {
    Attempt id;
    pid_t pid = 0;
    std::int64_t reserved_ms = 0;
    std::optional<std::int64_t> dispatched_ms;
    std::optional<std::int64_t> ended_ms;
    std::string outcome;
};

struct DurableRecoveryEvent {
    std::int64_t time_ms = 0;
    std::string type;
    pid_t pid = 0;
    std::optional<Attempt> attempt;
    std::string detail;
};

struct RecoveredTile {
    bool committed = false;
    std::uint64_t last_attempt = 0;
    std::vector<DurableAttemptRecord> history;
};

struct RecoveryState {
    std::uint64_t job_id = 0;
    std::vector<RecoveredTile> tiles;
    std::vector<DurableRecoveryEvent> events;
    bool reconciled = false;
};

class RecoveryStore {
public:
    explicit RecoveryStore(oslab::fs::FileSystem& filesystem);

    static std::string path(std::uint64_t job_id);
    static std::int64_t to_epoch_ms(WallClock::time_point timestamp);

    void reserve_attempt(Attempt attempt, WallClock::time_point timestamp);
    void mark_dispatched(Attempt attempt, pid_t pid,
                         WallClock::time_point timestamp);
    void finish_attempt(Attempt attempt, pid_t pid, std::string outcome,
                        WallClock::time_point timestamp);
    void append_event(std::uint64_t job_id, DurableRecoveryEvent event);
    void append_event(std::uint64_t job_id, WallClock::time_point timestamp,
                      std::string type, pid_t pid,
                      std::optional<Attempt> attempt, std::string detail);

    RecoveryState load(std::uint64_t job_id, std::size_t tile_count);
    RecoveryState reconcile(const storage::RecoveryJob& storage_job,
                            WallClock::time_point timestamp);

private:
    oslab::fs::FileSystem& filesystem_;
};

std::vector<pv::RecoveredTile> scheduler_tiles(const RecoveryState& state);

} // namespace pv::recovery
