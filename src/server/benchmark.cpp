#include "parallelvision/dispatch_loop.hpp"

#include <algorithm>
#include <array>
#include <iostream>
#include <stdexcept>

using namespace std::chrono_literals;

namespace {

struct Case {
    pv::Priority priority;
    pv::Operation operation;
    int width;
    int height;
    std::chrono::milliseconds arrival;
};

constexpr std::array workload{
    Case{pv::Priority::normal, pv::Operation::blur, 1537, 1025, 0ms},
    Case{pv::Priority::high, pv::Operation::gray, 513, 257, 4ms},
    Case{pv::Priority::normal, pv::Operation::invert, 769, 513, 8ms},
    Case{pv::Priority::high, pv::Operation::blur, 1025, 513, 12ms}
};

double ms(pv::Clock::duration span) {
    return std::chrono::duration<double, std::milli>(span).count();
}

void run(const char* executable, pv::Policy policy, const char* name, int repeat) {
    std::vector<pv::Image> images;
    for (const auto& item : workload)
        images.push_back({item.width, item.height, 3,
            pv::Bytes(static_cast<std::size_t>(item.width) * item.height * 3, 42)});

    pv::DispatchLoop loop(executable, policy);
    auto& scheduler = loop.scheduler();
    const auto start = pv::Clock::now();
    std::size_t submitted = 0;
    std::size_t finished = 0;
    const auto source = [&](std::uint64_t job) -> const pv::Image& { return images.at(job - 1); };
    const auto result = [&](pv::TileResult&& event) {
        if (!scheduler.begin_commit(event) || !scheduler.committed(event.attempt, pv::Clock::now()))
            throw std::runtime_error("unexpected result in scheduling benchmark");
        const auto& job = scheduler.jobs().at(event.attempt.job_id);
        if (job.committed == job.tiles.size())
            ++finished;
    };
    const auto exit = [](const pv::WorkerExit&) {
        throw std::runtime_error("worker exited during scheduling benchmark");
    };

    while (finished < workload.size()) {
        const auto now = pv::Clock::now();
        if (now - start > 15s)
            throw std::runtime_error("scheduling benchmark timed out");
        while (submitted < workload.size() && now - start >= workload[submitted].arrival) {
            const auto& item = workload[submitted];
            scheduler.submit(submitted + 1, item.priority, item.operation, item.width, item.height, now);
            ++submitted;
        }
        loop.step(1ms, source, result, exit);
    }

    for (const auto& [id, job] : scheduler.jobs()) {
        auto first = pv::Clock::time_point::max();
        auto last = job.submitted;
        pv::Clock::duration max_tile_wait{};
        for (const auto& tile : job.tiles) {
            const auto& record = tile.history.at(0);
            first = std::min(first, record.dispatched);
            last = std::max(last, record.ended.value());
            max_tile_wait = std::max(max_tile_wait, record.dispatched - record.enqueued);
        }
        std::cout << name << ',' << repeat << ',' << id << ','
                  << (job.priority == pv::Priority::high ? "high" : "normal") << ','
                  << workload[id - 1].arrival.count() << ',' << ms(job.submitted - start) << ','
                  << ms(first - job.submitted) << ',' << ms(last - job.submitted) << ','
                  << ms(max_tile_wait) << '\n';
    }
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc != 2)
            throw std::invalid_argument("usage: pv_schedule_benchmark ABS_WORKER_EXECUTABLE");
        std::cout << "policy,repeat,job_id,priority,planned_arrival_ms,actual_arrival_ms,first_wait_ms,turnaround_ms,max_tile_wait_ms\n";
        for (int repeat = 1; repeat <= 3; ++repeat) {
            run(argv[1], pv::Policy::priority, "priority", repeat);
            run(argv[1], pv::Policy::fcfs, "fcfs", repeat);
            run(argv[1], pv::Policy::sjf, "sjf", repeat);
        }
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
