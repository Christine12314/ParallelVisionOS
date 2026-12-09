#include "common/filesystem.hpp"
#include "parallelvision/recovery_store.hpp"
#include "parallelvision/storage.hpp"

#include <nlohmann/json.hpp>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <unistd.h>

using namespace std::chrono_literals;
using namespace pv;
using namespace pv::recovery;
using namespace pv::storage;
using oslab::fs::ErrorCode;
using oslab::fs::FileSystem;
using oslab::fs::FsError;

namespace {

void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

template<class Fn>
void expect_fs_error(ErrorCode expected, Fn action) {
    try {
        action();
    } catch (const FsError& error) {
        check(error.code() == expected, "unexpected filesystem error code");
        return;
    }
    throw std::runtime_error("expected filesystem error was not thrown");
}

struct Fixture {
    std::filesystem::path folder;
    std::filesystem::path image;

    Fixture() {
        auto pattern = (std::filesystem::temp_directory_path() /
                        "pv-d-recovery-XXXXXX").string();
        auto* created = ::mkdtemp(pattern.data());
        if (!created)
            throw std::runtime_error("mkdtemp failed");
        folder = created;
        image = folder / "disk.img";
        FileSystem::format(image.string(), {16ULL * 1024 * 1024, 512});
    }

    ~Fixture() {
        std::error_code ignored;
        std::filesystem::remove_all(folder, ignored);
    }
};

Image input_image() {
    return {1, 1, 3, Bytes{40, 40, 40}};
}

Manifest create_gray_job(JobStorage& storage, std::uint64_t job_id) {
    return storage.create_job(
        job_id, "user1", Operation::gray, Priority::normal,
        encode_png(input_image())
    );
}

TileResult gray_result(Attempt attempt, pid_t pid = ::getpid()) {
    return {attempt, pid, {1, 1, 1, Bytes{40}}};
}

WallClock::time_point at_ms(std::int64_t value) {
    return WallClock::time_point(std::chrono::milliseconds(value));
}

void round_trip() {
    Fixture fixture;
    const Attempt attempt{101, 1, 1};
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, attempt.job_id);
        RecoveryStore recovery(filesystem);
        const auto empty = recovery.load(attempt.job_id, 1);
        check(empty.tiles.size() == 1 &&
                  empty.tiles[0].last_attempt == 0 &&
                  empty.tiles[0].history.empty() && empty.events.empty(),
              "missing recovery file did not produce an empty state");
        recovery.reserve_attempt(attempt, at_ms(1234));
        recovery.reserve_attempt(attempt, at_ms(1235));
        recovery.mark_dispatched(attempt, ::getpid(), at_ms(1240));
        recovery.append_event(
            attempt.job_id,
            DurableRecoveryEvent{
                1250, "dispatch_reserved", ::getpid(), attempt, "durable"
            }
        );
        filesystem.close();
    }

    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        RecoveryStore recovery(filesystem);
        const auto loaded = recovery.load(attempt.job_id, 1);
        check(loaded.tiles.size() == 1, "round-trip tile count changed");
        check(loaded.tiles[0].last_attempt == 1,
              "round-trip last attempt changed");
        check(loaded.tiles[0].history.size() == 1,
              "idempotent reserve duplicated history");
        const auto& record = loaded.tiles[0].history[0];
        check(record.id == attempt && record.pid == ::getpid() &&
                  record.reserved_ms == 1234 &&
                  record.dispatched_ms == 1240 &&
                  !record.ended_ms && record.outcome == "running",
              "round-trip durable attempt changed");
        check(loaded.events.size() == 1 &&
                  loaded.events[0].time_ms == 1250 &&
                  loaded.events[0].type == "dispatch_reserved" &&
                  loaded.events[0].attempt == attempt,
              "round-trip recovery event changed");
        const auto json = nlohmann::json::parse(
            filesystem.read(RecoveryStore::path(attempt.job_id))
        );
        check(json["job_id"].is_string() &&
                  json["tiles"][0]["tile_id"] == "1" &&
                  json["tiles"][0]["history"][0]["id"]["attempt_id"] == "1",
              "recovery IDs are not canonical JSON strings");
        filesystem.close();
    }
}

void dispatched_missing_restarts_with_next_attempt() {
    Fixture fixture;
    constexpr std::uint64_t job_id = 102;
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, job_id);
        RecoveryStore recovery(filesystem);
        for (std::uint64_t id = 1; id <= 2; ++id) {
            const Attempt attempt{job_id, 1, id};
            recovery.reserve_attempt(attempt, at_ms(1000 + id));
            recovery.mark_dispatched(attempt, ::getpid(), at_ms(1010 + id));
            recovery.finish_attempt(
                attempt, ::getpid(), "terminated", at_ms(1020 + id)
            );
        }
        const Attempt running{job_id, 1, 3};
        recovery.reserve_attempt(running, at_ms(1030));
        recovery.mark_dispatched(running, ::getpid(), at_ms(1040));
        filesystem.close();
    }

    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        RecoveryStore recovery(filesystem);
        const auto storage_job = storage.inspect_recovery(job_id);
        check(storage_job && storage_job->committed.empty() &&
                  storage_job->missing == std::vector<std::uint64_t>{1},
              "C did not classify the absent tile as missing");
        const auto state = recovery.reconcile(*storage_job, at_ms(2000));
        check(!state.tiles[0].committed &&
                  state.tiles[0].last_attempt == 3 &&
                  state.tiles[0].history.back().outcome ==
                      "interrupted_by_restart" &&
                  state.tiles[0].history.back().ended_ms == 2000,
              "missing running attempt was not interrupted on recovery");

        Scheduler scheduler;
        scheduler.resume_job(
            job_id, storage_job->manifest.priority,
            storage_job->manifest.operation, storage_job->manifest.tiles,
            scheduler_tiles(state), Clock::now()
        );
        const auto candidate = scheduler.next(Clock::now());
        check(candidate && candidate->job_id == job_id &&
                  candidate->tile_id == 1 && candidate->attempt_id == 4,
              "resumed Scheduler did not advance to attempt four");
        filesystem.close();
    }
}

void committed_tile_overrides_running_history() {
    Fixture fixture;
    constexpr std::uint64_t job_id = 103;
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, job_id);
        RecoveryStore recovery(filesystem);
        const Attempt previous{job_id, 1, 1};
        recovery.reserve_attempt(previous, at_ms(3000));
        recovery.mark_dispatched(previous, ::getpid(), at_ms(3010));
        recovery.finish_attempt(previous, ::getpid(), "terminated", at_ms(3020));
        const Attempt committed{job_id, 1, 2};
        recovery.reserve_attempt(committed, at_ms(3030));
        recovery.mark_dispatched(committed, ::getpid(), at_ms(3040));

        storage.store_tile(gray_result(committed));
        check(storage.read_tile(job_id, 1).result.attempt == committed,
              "real JobStorage did not persist the tile");
        filesystem.close();
    }

    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        RecoveryStore recovery(filesystem);
        const auto storage_job = storage.inspect_recovery(job_id);
        check(storage_job && storage_job->committed ==
                  std::vector<Attempt>{{job_id, 1, 2}} &&
                  storage_job->missing.empty(),
              "C did not report the durable tile as committed");
        const auto state = recovery.reconcile(*storage_job, at_ms(4000));
        check(state.tiles[0].committed &&
                  state.tiles[0].last_attempt == 2 &&
                  state.tiles[0].history.back().outcome ==
                      "committed_recovered" &&
                  state.tiles[0].history.back().ended_ms == 4000,
              "C committed fact did not repair stale D running history");

        Scheduler scheduler;
        scheduler.resume_job(
            job_id, storage_job->manifest.priority,
            storage_job->manifest.operation, storage_job->manifest.tiles,
            scheduler_tiles(state), Clock::now()
        );
        check(scheduler.ready_count() == 0 &&
                  scheduler.jobs().at(job_id).committed == 1,
              "C committed tile was re-enqueued by Scheduler");
        filesystem.close();
    }
}

void old_attempt_result_is_rejected_after_resume() {
    Fixture fixture;
    constexpr std::uint64_t job_id = 104;
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, job_id);
        RecoveryStore recovery(filesystem);
        for (std::uint64_t id = 1; id <= 3; ++id) {
            const Attempt attempt{job_id, 1, id};
            recovery.reserve_attempt(attempt, at_ms(5000 + id));
            if (id < 3)
                recovery.finish_attempt(
                    attempt, 0, "commit_failed", at_ms(5010 + id)
                );
        }
        filesystem.close();
    }

    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        RecoveryStore recovery(filesystem);
        const auto storage_job = storage.inspect_recovery(job_id);
        check(storage_job.has_value(),
              "created job disappeared before Scheduler resume");
        const auto state = recovery.reconcile(*storage_job, at_ms(6000));
        Scheduler scheduler;
        scheduler.resume_job(
            job_id, storage_job->manifest.priority,
            storage_job->manifest.operation, storage_job->manifest.tiles,
            scheduler_tiles(state), Clock::now()
        );

        const auto selected = Clock::now();
        const auto next = scheduler.next(selected);
        check(next && next->attempt_id == 4,
              "resumed Scheduler did not reserve attempt four");
        const auto pid = ::getpid();
        scheduler.dispatched(*next, pid, selected, Clock::now());

        const TileResult stale = gray_result({job_id, 1, 3}, pid);
        check(!scheduler.begin_commit(stale),
              "old attempt result was accepted after restart");
        const TileResult current = gray_result(*next, pid);
        check(scheduler.begin_commit(current),
              "current resumed attempt result was rejected");
        filesystem.close();
    }
}

void corrupt_state_is_not_treated_as_empty() {
    Fixture fixture;
    constexpr std::uint64_t job_id = 105;
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, job_id);
        const std::string damaged = "{not valid json";
        filesystem.write_atomic(
            RecoveryStore::path(job_id),
            oslab::fs::Bytes(damaged.begin(), damaged.end())
        );
        RecoveryStore recovery(filesystem);
        expect_fs_error(ErrorCode::corrupt, [&] {
            (void)recovery.load(job_id, 1);
        });
        filesystem.close();
    }
}

void backward_wall_clock_does_not_corrupt_reconciliation() {
    Fixture fixture;
    constexpr std::uint64_t job_id = 106;
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        create_gray_job(storage, job_id);
        RecoveryStore recovery(filesystem);
        const Attempt attempt{job_id, 1, 1};
        recovery.reserve_attempt(attempt, at_ms(7000));
        recovery.mark_dispatched(attempt, ::getpid(), at_ms(8000));
        filesystem.close();
    }
    {
        FileSystem filesystem(fixture.image.string());
        JobStorage storage(filesystem);
        RecoveryStore recovery(filesystem);
        const auto stored = storage.inspect_recovery(job_id);
        check(stored.has_value(), "stored job disappeared");
        const auto state = recovery.reconcile(*stored, at_ms(4000));
        check(state.tiles[0].history.back().ended_ms == 8000,
              "restart timestamp preceded dispatched timestamp");
        check(recovery.load(job_id, 1).tiles[0].history.back().outcome ==
                  "interrupted_by_restart",
              "clamped restart state was not durable and readable");
        filesystem.close();
    }
}

} // namespace

int main() {
    try {
        round_trip();
        dispatched_missing_restarts_with_next_attempt();
        committed_tile_overrides_running_history();
        old_attempt_result_is_rejected_after_resume();
        corrupt_state_is_not_treated_as_empty();
        backward_wall_clock_does_not_corrupt_reconciliation();
        std::cout << "D recovery store restart scenarios: PASS\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "D recovery store test failed: " << error.what() << '\n';
        return 1;
    }
}
