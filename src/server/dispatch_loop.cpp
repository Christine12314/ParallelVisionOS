#include "parallelvision/dispatch_loop.hpp"

#include <algorithm>
#include <stdexcept>

namespace pv {

DispatchLoop::DispatchLoop(const std::filesystem::path& worker_executable, Policy policy,
                           std::chrono::milliseconds demo_delay,
                           std::chrono::milliseconds aging_after)
    : scheduler_(policy, aging_after), pool_(worker_executable, 4, demo_delay) {
    const auto deadline = Clock::now() + std::chrono::seconds(5);
    while (Clock::now() < deadline) {
        const auto states = pool_.snapshot();
        if (states.size() == 4 && std::all_of(states.begin(), states.end(), [](const auto& worker) {
                return worker.ready && !worker.stopping;
            }))
            return;
        if (!pool_.poll_once(std::chrono::milliseconds(20)).exits.empty())
            throw std::runtime_error("worker exited before the pool was ready");
    }
    throw std::runtime_error("timed out waiting for four workers");
}

void DispatchLoop::step(std::chrono::milliseconds timeout, const Source& source,
                        const OnResult& on_result, const OnExit& on_exit,
                        const SourceError& on_source_error,
                        const BeforeDispatch& before_dispatch,
                        const AfterDispatch& after_dispatch) {
    auto events = pool_.poll_once(timeout);
    for (auto& result : events.results)
        on_result(std::move(result));
    for (const auto& exit : events.exits)
        on_exit(exit);

    for (const auto& worker : pool_.snapshot()) {
        if (!worker.ready || worker.stopping || worker.assignment)
            continue;
        const auto now = Clock::now();
        const auto attempt = scheduler_.next(now);
        if (!attempt)
            break;
        const auto& job = scheduler_.jobs().at(attempt->job_id);
        const auto& tile = job.tiles.at(attempt->tile_id - 1);
        const Image* image;
        try {
            image = &source(attempt->job_id);
        } catch (const std::exception& error) {
            if (!on_source_error)
                throw;
            on_source_error(attempt->job_id, error);
            continue;
        }
        const auto task = make_tile(*image, tile.rect, *attempt, job.operation);
        if (before_dispatch)
            before_dispatch(*attempt);
        if (pool_.dispatch(worker.pid, task)) {
            scheduler_.dispatched(*attempt, worker.pid, now, Clock::now());
            if (after_dispatch)
                after_dispatch(*attempt, worker.pid);
        }
    }
    pool_.sample_load(scheduler_.ready_count(), Clock::now());
}

} // namespace pv
