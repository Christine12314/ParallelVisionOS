#include "parallelvision/dispatch_loop.hpp"
#include "parallelvision/sessions.hpp"

#include <algorithm>
#include <iostream>
#include <set>
#include <stdexcept>

using namespace std::chrono_literals;
using namespace pv;

namespace {

void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

void check_policies() {
    const Clock::time_point now{};
    for (const auto policy : {Policy::priority, Policy::fcfs, Policy::sjf, Policy::aging}) {
        Scheduler scheduler(policy, 10ms);
        scheduler.submit(1, Priority::normal, Operation::blur, 256, 256, now);
        scheduler.submit(2, Priority::high, Operation::gray, 256, 256, now + 1ms);
        scheduler.submit(3, Priority::high, Operation::gray, 1, 1, now + 2ms);
        const auto first = scheduler.next(now + 2ms);
        const auto expected = policy == Policy::fcfs ? 1 : policy == Policy::sjf ? 3 : 2;
        check(first && first->job_id == static_cast<std::uint64_t>(expected), "incorrect policy order");
        if (policy == Policy::aging)
            check(scheduler.next(now + 10ms)->job_id == 1, "old normal tile did not age");
    }
}

void check_sessions() {
    Sessions sessions("one", "two", "three");
    check(!sessions.login("user1", "two"), "bad password accepted");
    const auto one = sessions.login("user1", "one");
    const auto two = sessions.login("user2", "two");
    const auto admin = sessions.login("admin", "three");
    check(one && two && admin && *one != *two, "independent login failed");
    const auto user = sessions.authenticate(*one);
    const auto administrator = sessions.authenticate(*admin);
    check(user && user->can_access("user1") && !user->can_access("user2"), "owner isolation failed");
    check(administrator && administrator->can_access("user2"), "administrator scope failed");
}

void check_worker_pool(const char* executable) {
    DispatchLoop loop(executable, Policy::priority, 120ms);
    const Image image{513, 257, 3, Bytes(513 * 257 * 3, 31)};
    const Image high{1, 1, 3, Bytes(3, 47)};
    auto& scheduler = loop.scheduler();
    scheduler.submit(1, Priority::normal, Operation::blur, image.width, image.height, Clock::now());
    auto source = [&](std::uint64_t id) -> const Image& { return id == 1 ? image : high; };

    // Model only the acknowledgments the real D/C adapters will issue.
    std::map<std::uint64_t, Image> committed;
    std::optional<Attempt> old_attempt;
    auto result = [&](TileResult&& value) {
        check(scheduler.begin_commit(value), "result did not match running attempt");
        check(!scheduler.begin_commit(value), "duplicate accepted before commit");
        if (value.attempt.job_id == 1)
            committed.emplace(value.attempt.tile_id, std::move(value.image));
        check(scheduler.committed(value.attempt, Clock::now()), "commit transition failed");
        check(!scheduler.committed(value.attempt, Clock::now()), "duplicate commit counted");
    };
    auto exit = [&](const WorkerExit& value) {
        check(value.assignment && value.reason == ExitReason::terminated, "unexpected exit");
        old_attempt = value.assignment;
        check(scheduler.retry(*value.assignment, value.pid, Clock::now(), "terminated"), "retry failed");
        check(!scheduler.retry(*value.assignment, value.pid, Clock::now(), "duplicate"), "duplicate retry accepted");
        loop.spawn_worker();
    };

    loop.step(0ms, source, result, exit);
    const auto workers = loop.workers();
    std::set<pid_t> pids;
    for (const auto& worker : workers)
        if (worker.assignment)
            pids.insert(worker.pid);
    check(pids.size() == 4, "expected four assigned workers");
    scheduler.submit(2, Priority::high, Operation::gray, 1, 1, Clock::now());
    check(scheduler.next(Clock::now())->job_id == 2, "high priority did not overtake queued work");
    check(loop.terminate_worker(workers.front().pid), "busy worker termination failed");

    const auto deadline = Clock::now() + 8s;
    while (Clock::now() < deadline &&
           (scheduler.jobs().at(1).committed != 6 || scheduler.jobs().at(2).committed != 1))
        loop.step(20ms, source, result, exit);

    check(old_attempt.has_value(), "missing Worker exit");
    const auto& normal = scheduler.jobs().at(1);
    const auto& retried = normal.tiles.at(old_attempt->tile_id - 1);
    check(retried.history.size() == 2 && retried.attempt == old_attempt->attempt_id + 1,
          "retry did not allocate a new attempt");
    const auto high_dispatch = scheduler.jobs().at(2).tiles.front().history.at(0).dispatched;
    check(normal.tiles.at(4).history.at(0).dispatched >= high_dispatch &&
          normal.tiles.at(5).history.at(0).dispatched >= normal.tiles.at(4).history.at(0).dispatched,
          "priority or FIFO order violated at dispatch");

    std::vector<Image> tiles;
    for (auto& entry : committed)
        tiles.push_back(std::move(entry.second));
    const auto assembled = assemble_image(image.width, image.height, Operation::blur, tiles);
    check(assembled.pixels == serial_image(image, Operation::blur).pixels,
          "retried output differs from serial reference");
}

} // namespace

int main(int argc, char** argv) {
    try {
        check(argc == 2, "worker executable argument required");
        check_policies();
        check_sessions();
        check_worker_pool(argv[1]);
        std::cout << "A scheduler and real Worker pool verified\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
