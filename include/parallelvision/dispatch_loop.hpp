#pragma once

#include "parallelvision/scheduler.hpp"

#include <functional>

namespace pv {

// Construct and use on the server's single event-loop thread.
class DispatchLoop {
public:
    using Source = std::function<const Image&(std::uint64_t)>;
    using OnResult = std::function<void(TileResult&&)>;
    using SourceError = std::function<void(std::uint64_t, const std::exception&)>;
    using OnExit = std::function<void(const WorkerExit&)>;
    using BeforeDispatch = std::function<void(Attempt)>;
    using AfterDispatch = std::function<void(Attempt, pid_t)>;

    explicit DispatchLoop(const std::filesystem::path& worker_executable,
                          Policy policy = Policy::priority,
                          std::chrono::milliseconds demo_delay = {},
                          std::chrono::milliseconds aging_after = std::chrono::seconds(2));

    void step(std::chrono::milliseconds timeout, const Source& source,
              const OnResult& on_result, const OnExit& on_exit, const SourceError& on_source_error = {},
              const BeforeDispatch& before_dispatch = {}, const AfterDispatch& after_dispatch = {});

    Scheduler& scheduler() { return scheduler_; }
    std::vector<WorkerState> workers() const { return pool_.snapshot(); }
    bool terminate_worker(pid_t pid) { return pool_.terminate_worker(pid); }
    pid_t spawn_worker() { return pool_.spawn_worker(); }
    std::size_t target_count() const { return pool_.target_count(); }
    const auto& pool_size_history() const { return pool_.size_history(); }
    bool dynamic_workers_enabled() const { return pool_.dynamic_enabled(); }
    void enable_dynamic_workers(DynamicPolicy policy = {}) { pool_.enable_dynamic(policy); }

private:
    Scheduler scheduler_;
    WorkerPool pool_;
};

} // namespace pv
