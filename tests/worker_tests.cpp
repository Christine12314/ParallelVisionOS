#include "parallelvision/worker.hpp"
#include "../src/worker/protocol.hpp"
#include "../src/worker/dynamic_policy.hpp"

#include <algorithm>
#include <cerrno>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <random>
#include <set>
#include <stdexcept>
#include <thread>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

using namespace std::chrono_literals;

namespace {
void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

std::vector<pv::WorkerState> ready(pv::WorkerPool& pool, std::size_t minimum) {
    const auto deadline = pv::Clock::now() + 6s;
    while (pv::Clock::now() < deadline) {
        require(pool.poll_once(20ms).exits.empty(), "worker failed to start");
        const auto snapshot = pool.snapshot();
        std::vector<pv::WorkerState> states;
        for (const auto& state : snapshot)
            if (state.ready && !state.stopping && !state.assignment)
                states.push_back(state);
        if (states.size() >= minimum) return states;
    }
    throw std::runtime_error("worker readiness timed out");
}

pv::Image fixture(int width, int height) {
    pv::Image image{width, height, 3, pv::Bytes(static_cast<std::size_t>(width * height * 3))};
    std::mt19937 generator(17);
    for (auto& p : image.pixels) p = static_cast<std::uint8_t>(generator());
    return image;
}

void pixels(pv::WorkerPool& pool, int width, int height, pv::Operation op) {
    const auto source = fixture(width, height);
    const auto rects = pv::split_image(width, height);
    const auto workers = ready(pool, 4);
    std::size_t next = 0;
    for (const auto& worker : workers) {
        if (next == rects.size()) break;
        const auto task = pv::make_tile(source, rects[next], {1, next + 1, 1}, op);
        require(pool.dispatch(worker.pid, task), "dispatch failed");
        require(!pool.dispatch(worker.pid, task), "busy worker accepted another tile");
        ++next;
    }
    const auto states = pool.snapshot();
    std::set<pid_t> busy;
    for (const auto& state : states)
        if (state.assignment) busy.insert(state.pid);
    require(busy.size() == std::min<std::size_t>(4, rects.size()), "busy PIDs are not unique");

    std::vector<pv::Image> completed(rects.size());
    std::size_t count = 0;
    const auto deadline = pv::Clock::now() + 6s;
    while (count < rects.size() && pv::Clock::now() < deadline) {
        auto events = pool.poll_once(25ms);
        require(events.exits.empty(), "unexpected worker exit");
        for (auto& result : events.results) {
            require(result.attempt.tile_id && result.attempt.tile_id <= rects.size(), "wrong tile ID");
            auto& slot = completed[result.attempt.tile_id - 1];
            require(slot.pixels.empty(), "duplicate tile");
            slot = std::move(result.image);
            ++count;
            if (next < rects.size()) {
                require(pool.dispatch(result.pid, pv::make_tile(source, rects[next], {1, next + 1, 1}, op)),
                        "idle worker did not accept work");
                ++next;
            }
        }
    }
    require(count == rects.size(), "parallel output timed out");
    auto parallel = pv::assemble_image(width, height, op, completed);
    auto serial = pv::serial_image(source, op);
    require(parallel.channels == serial.channels && parallel.pixels == serial.pixels,
            "parallel pixels differ from serial");
}

void recovery(const std::filesystem::path& executable, bool admin) {
    const auto source = fixture(513, 259);
    const auto rects = pv::split_image(source.width, source.height);
    const auto task = pv::make_tile(source, rects[0], {99, 1, 7}, pv::Operation::blur);
    pv::WorkerPool pool(executable, 4, 350ms);
    auto workers = ready(pool, 4);
    const auto victim = workers[0].pid, survivor = workers[1].pid;
    require(pool.dispatch(victim, task), "fault test dispatch failed");
    require(pool.dispatch(survivor, pv::make_tile(source, rects[1], {99, 2, 7}, pv::Operation::blur)),
            "survivor dispatch failed");
    require(!pool.terminate_worker(workers[2].pid), "idle worker accepted administrator termination");
    require(pool.poll_once(0ms).results.empty(), "demo delay was not applied");
    std::this_thread::sleep_for(30ms);
    require(admin ? pool.terminate_worker(victim) : kill(victim, SIGKILL) == 0, "termination failed");

    bool saw_exit = false, saw_retry = false, saw_survivor = false;
    pid_t replacement = -1;
    const auto deadline = pv::Clock::now() + 6s;
    while ((!saw_retry || !saw_survivor) && pv::Clock::now() < deadline) {
        auto events = pool.poll_once(20ms);
        for (const auto& event : events.exits) {
            require(!saw_exit && event.pid == victim && event.assignment && *event.assignment == task.attempt,
                    "exit does not carry the victim assignment");
            require(WIFSIGNALED(event.wait_status) && WTERMSIG(event.wait_status) == SIGKILL,
                    "wrong waitpid status");
            require(!admin || event.reason == pv::ExitReason::terminated, "wrong termination reason");
            require(waitpid(victim, nullptr, WNOHANG) == -1 && errno == ECHILD,
                    "victim was not reaped");
            saw_exit = true;
            replacement = pool.spawn_worker();
        }
        for (const auto& result : events.results) {
            require(result.pid != victim, "failed attempt produced a result");
            if (result.attempt.tile_id == 2) {
                require(result.pid == survivor && !saw_survivor, "untouched work did not finish once");
                saw_survivor = true;
            } else {
                require(saw_exit && result.pid == replacement && result.attempt == pv::Attempt{99, 1, 8},
                        "invalid retry result");
                const auto expected = pv::serial_image(source, pv::Operation::blur);
                for (int y = 0; y < task.rect.height; ++y)
                    require(std::equal(result.image.pixels.data() + y * task.rect.width * 3,
                                       result.image.pixels.data() + (y + 1) * task.rect.width * 3,
                                       expected.pixels.data() + y * source.width * 3),
                            "retried image differs");
                saw_retry = true;
            }
        }
        if (replacement > 0) {
            for (const auto& worker : pool.snapshot()) {
                if (worker.pid == replacement && worker.ready && !worker.assignment && !saw_retry) {
                    auto retry = task;
                    ++retry.attempt.attempt_id;
                    require(pool.dispatch(replacement, retry), "replacement refused retry");
                }
            }
        }
    }
    require(saw_exit && saw_retry && saw_survivor, "fault recovery demonstration timed out");
}

void dynamic(const std::filesystem::path& executable) {
    pv::WorkerPool pool(executable, 4, 350ms);
    const auto workers = ready(pool, 4);
    pool.enable_dynamic({8, 2, 20ms, 40ms, 1000ms});
    const auto source = fixture(7, 7);
    for (std::size_t i = 0; i < workers.size(); ++i) {
        require(pool.dispatch(workers[i].pid,
                              pv::make_tile(source, {0, 0, 7, 7}, {1, i + 1, 1}, pv::Operation::invert)),
                "dynamic test dispatch failed");
    }
    pool.poll_once(0ms); // send tasks before measuring worker waiting time
    pool.poll_once(20ms);
    const auto now = pv::Clock::now();
    pool.sample_load(10000, now);
    pool.sample_load(10000, now + 5ms);
    require(pool.target_count() == 4, "single sample unexpectedly grew the pool");
    pool.sample_load(10000, now + 20ms);
    pool.sample_load(10000, now + 40ms);
    require(pool.target_count() == 8, "sustained backlog did not grow in a bounded batch");
    const auto expanded = ready(pool, 8);
    const auto idle_start = pv::Clock::now();
    pool.sample_load(0, idle_start);
    pool.sample_load(0, idle_start + 20ms);
    require(pool.target_count() == 8, "short idle gap discarded warm workers");
    // Keep four children genuinely assigned while the surplus ages out.
    for (std::size_t i = 0; i < 4; ++i)
        require(pool.dispatch(expanded[i].pid,
            pv::make_tile(source, {0, 0, 7, 7}, {2, i + 1, 1}, pv::Operation::invert)),
            "warm worker did not accept a second burst");
    pool.sample_load(0, idle_start + 1020ms);
    pool.sample_load(0, idle_start + 1040ms);
    require(pool.target_count() == 4, "idle workers did not shrink pool");
    std::size_t exits = 0, results = 0;
    const auto deadline = pv::Clock::now() + 3s;
    while (pv::Clock::now() < deadline) {
        auto events = pool.poll_once(20ms);
        results += events.results.size();
        for (const auto& exit : events.exits) {
            require(exit.reason == pv::ExitReason::scaled_down && !exit.assignment,
                    "scale-down killed active work");
            require(waitpid(exit.pid, nullptr, WNOHANG) == -1 && errno == ECHILD,
                    "scaled-down child became a zombie");
            ++exits;
        }
        if (exits == 4 && results == 4) return;
    }
    throw std::runtime_error("scale-down did not reap all surplus workers or lost active work");
}

void dynamic_admission() {
    using pv::detail::growth_target;
    require(growth_target(4, 8, 221, 0.5, 30, 100) == 4,
            "short real-work queue would pay unnecessary startup cost");
    require(growth_target(4, 8, 20, 100, 30, 100) == 8,
            "slow sustained work was not admitted");
    require(growth_target(4, 8, 1, 1000, 30, 100) == 4,
            "tail of a job caused expansion");
    require(growth_target(4, 8, 20, 100, 300, 100) == 4,
            "growth ignored measured startup cost");
    require(growth_target(4, 6, 20, 100, 30, 100) == 6,
            "growth exceeded configured capacity");
    require(growth_target(8, 8, 1000, 100, 30, 100) == 8,
            "growth exceeded hard capacity");
    require(growth_target(4, 8, 1000, 0, 30, 100) == 4,
            "unknown service time caused speculative expansion");
}

void dynamic_launch_failure(const std::filesystem::path& executable) {
    char directory[] = "/tmp/pv-scale-failure-XXXXXX";
    require(mkdtemp(directory) != nullptr, "cannot create launch-failure fixture");
    const auto link = std::filesystem::path(directory) / "worker";
    try {
        std::filesystem::create_symlink(std::filesystem::absolute(executable), link);
        pv::WorkerPool pool(link, 4, 350ms);
        const auto workers = ready(pool, 4);
        pool.enable_dynamic({8, 2, 20ms, 40ms});
        const auto source = fixture(7, 7);
        for (std::size_t i = 0; i < workers.size(); ++i)
            require(pool.dispatch(workers[i].pid,
                pv::make_tile(source, {0, 0, 7, 7}, {3, i + 1, 1}, pv::Operation::invert)),
                "launch-failure dispatch failed");
        // Existing processes survive; only an optional expansion now gets ENOENT.
        std::filesystem::remove(link);
        pool.poll_once(0ms);
        pool.poll_once(20ms);
        const auto now = pv::Clock::now();
        pool.sample_load(10000, now + 100ms);
        pool.sample_load(10000, now + 120ms);
        require(pool.target_count() == 4 && pool.snapshot().size() == 4,
                "failed expansion leaked target capacity");
        std::size_t completed = 0;
        const auto deadline = pv::Clock::now() + 3s;
        while (completed < 4 && pv::Clock::now() < deadline) {
            auto events = pool.poll_once(20ms);
            require(events.exits.empty(), "optional expansion damaged existing children");
            completed += events.results.size();
        }
        require(completed == 4, "failed expansion lost existing work");
    } catch (...) {
        std::filesystem::remove(link);
        std::filesystem::remove(directory);
        throw;
    }
    std::filesystem::remove(directory);
}

void dynamic_parent_bottleneck(const std::filesystem::path& executable) {
    pv::WorkerPool pool(executable);
    const auto workers = ready(pool, 4);
    pool.enable_dynamic({8, 2, 20ms, 40ms});
    const auto source = fixture(7, 7);
    for (std::size_t i = 0; i < workers.size(); ++i)
        require(pool.dispatch(workers[i].pid,
            pv::make_tile(source, {0, 0, 7, 7}, {4, i + 1, 1}, pv::Operation::invert)),
            "parent-stall test dispatch failed");
    pool.poll_once(0ms); // send; this call does not wait for assigned work
    std::this_thread::sleep_for(100ms); // model synchronous parent-side storage
    const auto now = pv::Clock::now();
    pool.sample_load(10000, now);
    pool.sample_load(10000, now + 20ms);
    require(pool.target_count() == 4, "parent-side stall was mistaken for worker demand");
}

void fragmented_frame() {
    int fd[2];
    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, fd) == 0, "socketpair failed");
    const auto valid = pv::ipc::encode(pv::ipc::Kind::ready, {}, {});
    pv::ipc::Reader reader;
    pv::ipc::Frame frame{};
    require(write(fd[0], valid.data(), 5) == 5, "partial header write failed");
    require(reader.read(fd[1], frame) == pv::ipc::ReadStatus::pending, "short header accepted");
    require(write(fd[0], valid.data() + 5, valid.size() - 5) ==
                static_cast<ssize_t>(valid.size() - 5), "remaining header write failed");
    require(reader.read(fd[1], frame) == pv::ipc::ReadStatus::frame, "split header not recovered");
    const auto incomplete = pv::ipc::encode(pv::ipc::Kind::task, {1, 2, 3}, {4, 5});
    require(write(fd[0], incomplete.data(), incomplete.size() - 1) ==
                static_cast<ssize_t>(incomplete.size() - 1), "partial payload write failed");
    close(fd[0]);
    bool rejected = false;
    try {
        reader.read(fd[1], frame);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    close(fd[1]);
    require(rejected, "truncated payload was accepted");
}
} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2) throw std::runtime_error("worker path is required");
        fragmented_frame();
        dynamic_admission();
        {
            pv::WorkerPool pool(argv[1]);
            for (auto op : {pv::Operation::gray, pv::Operation::invert, pv::Operation::blur})
                pixels(pool, 519, 263, op);
            pixels(pool, 1, 1, pv::Operation::blur);
            pixels(pool, 1, 257, pv::Operation::blur);
        }
        recovery(argv[1], true);
        recovery(argv[1], false);
        dynamic(argv[1]);
        dynamic_launch_failure(argv[1]);
        dynamic_parent_bottleneck(argv[1]);
        std::cout << "worker integration checks passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
