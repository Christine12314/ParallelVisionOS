#include "parallelvision/worker.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <sys/resource.h>

using namespace std::chrono_literals;

namespace {
struct Options {
    std::string input;
    pv::Operation operation;
    std::string output;
    std::size_t workers = 4;
    std::size_t faults = 0;
    std::uint32_t seed = 42;
    std::chrono::milliseconds delay{0};
    std::chrono::milliseconds fault_interval{0};
    std::chrono::milliseconds gap{0};
    std::size_t jobs = 1;
    pv::DynamicPolicy scaling;
    bool dynamic = false;
    bool serial = false;
    bool quiet = false;
};

unsigned number(const std::string& value, unsigned max) {
    std::size_t end = 0;
    const auto n = std::stoul(value, &end);
    if (value.empty() || value.front() == '-' || end != value.size() || n > max)
        throw std::invalid_argument("option value out of range");
    return static_cast<unsigned>(n);
}

Options parse(int argc, char** argv) {
    if (argc < 4)
        throw std::invalid_argument(
            "usage: pv_worker_demo INPUT|--sample|--sample-large gray|invert|blur OUTPUT.png|- "
            "[--serial|--dynamic] [--workers N] [--jobs N] [--gap-ms N] "
            "[--faults N] [--seed N] [--delay-ms N] [--fault-interval-ms N] "
            "[--scale-max N] [--scale-period-ms N] [--scale-samples N] "
            "[--scale-cooldown-ms N] [--scale-idle-ms N] [--scale-min-backlog-ms N] [--quiet]");
    const std::string algorithm = argv[2];
    Options options{argv[1], pv::Operation::gray, argv[3]};
    if (algorithm == "invert") options.operation = pv::Operation::invert;
    else if (algorithm == "blur") options.operation = pv::Operation::blur;
    else if (algorithm != "gray") throw std::invalid_argument("unknown operation");
    for (int i = 4; i < argc; ++i) {
        const std::string flag = argv[i];
        if (flag == "--serial") options.serial = true;
        else if (flag == "--dynamic") options.dynamic = true;
        else if (flag == "--quiet") options.quiet = true;
        else {
            if (i + 1 == argc) throw std::invalid_argument("missing option argument: " + flag);
            const std::string value = argv[++i];
            if (flag == "--workers") options.workers = number(value, 8);
            else if (flag == "--jobs") options.jobs = number(value, 8);
            else if (flag == "--gap-ms") options.gap = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--faults") options.faults = number(value, 100);
            else if (flag == "--seed") options.seed = number(value, UINT32_MAX);
            else if (flag == "--delay-ms") options.delay = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--fault-interval-ms")
                options.fault_interval = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--scale-max") options.scaling.maximum = number(value, 8);
            else if (flag == "--scale-samples") options.scaling.samples = number(value, 100);
            else if (flag == "--scale-period-ms")
                options.scaling.period = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--scale-cooldown-ms")
                options.scaling.cooldown = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--scale-idle-ms")
                options.scaling.idle_timeout = std::chrono::milliseconds(number(value, 30000));
            else if (flag == "--scale-min-backlog-ms")
                options.scaling.minimum_backlog = std::chrono::milliseconds(number(value, 30000));
            else throw std::invalid_argument("unknown option: " + flag);
        }
    }
    if (!options.workers || !options.jobs || (options.dynamic && options.workers != 4) ||
        (options.serial && (options.dynamic || options.faults || options.delay.count() ||
                            options.jobs != 1 || options.gap.count())))
        throw std::invalid_argument("incompatible worker options");
    return options;
}

pv::Image input_image(const std::string& path) {
    if (path == "--sample" || path == "--sample-large") {
        const int width = path == "--sample" ? 1025 : 4097;
        const int height = path == "--sample" ? 769 : 3073;
        pv::Image image{width, height, 3, pv::Bytes(static_cast<std::size_t>(width) * height * 3)};
        std::mt19937 generator(1234);
        for (auto& pixel : image.pixels) pixel = static_cast<std::uint8_t>(generator());
        return image;
    }
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size <= 0 || size > 64 * 1024 * 1024)
        throw std::runtime_error("cannot read input or it exceeds 64 MiB");
    pv::Bytes data(static_cast<std::size_t>(size));
    file.seekg(0);
    if (!file.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size())))
        throw std::runtime_error("short input read");
    return pv::decode_image(data);
}

double cpu_seconds(int who) {
    rusage usage{};
    if (getrusage(who, &usage) != 0)
        throw std::runtime_error("getrusage failed");
    return usage.ru_utime.tv_sec + usage.ru_stime.tv_sec +
           (usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

pv::Image parallel(const Options& options, const pv::Image& image, const pv::Image& reference,
                   const std::filesystem::path& executable) {
    const auto rects = pv::split_image(image.width, image.height);
    const auto total = rects.size() * options.jobs;
    if (reference.pixels.size() * options.jobs > 256 * 1024 * 1024)
        throw std::invalid_argument("demo retained result limit is 256 MiB");
    std::vector<pv::Image> tiles(total);
    std::vector<std::uint64_t> tries(total, 0);
    std::deque<std::size_t> queue;
    const auto started = pv::Clock::now();
    auto next_arrival = started;
    auto next_fault = started;
    double elapsed = 0;
    const double cpu_before = cpu_seconds(RUSAGE_SELF) + cpu_seconds(RUSAGE_CHILDREN);
    std::vector<pv::Clock::time_point> enqueued(total), failed(total), assigned(total);
    std::size_t committed = 0, injected = 0, dispatched = 0, recovered = 0, peak = 0;
    std::size_t released_jobs = 0, peak_target = options.workers, grows = 0, shrinks = 0;
    double waiting_ms = 0, recovery_ms = 0, active_seconds = 0;
    auto job_start = started;
    const auto index_of = [&](const pv::Attempt& id) {
        if (!id.job_id || id.job_id > released_jobs || !id.tile_id || id.tile_id > rects.size())
            throw std::logic_error("event refers to an unknown demo tile");
        return (id.job_id - 1) * rects.size() + id.tile_id - 1;
    };
    std::mt19937 generator(options.seed);
    {
        pv::WorkerPool pool(executable, options.workers, options.delay);
        if (options.dynamic) pool.enable_dynamic(options.scaling);
        auto report = [&](const char* event, pid_t pid, const pv::Attempt& attempt) {
            if (options.quiet) return;
            const auto ms = std::chrono::duration<double, std::milli>(pv::Clock::now() - started).count();
            std::cout << "event=" << event << " ms=" << ms << " pid=" << pid
                      << " job=" << attempt.job_id << " tile=" << attempt.tile_id
                      << " attempt=" << attempt.attempt_id << '\n';
        };
        std::size_t observed_target = 0;
        const auto deadline = started + 30s + options.delay * (total + options.faults) +
                              options.gap * options.jobs + options.fault_interval * options.faults;
        const auto poll_wait = options.dynamic ? std::min(25ms, options.scaling.period) : 25ms;
        while (committed < total) {
            const auto now = pv::Clock::now();
            if (now > deadline)
                throw std::runtime_error("demo timed out");
            if (released_jobs < options.jobs && committed == released_jobs * rects.size() &&
                now >= next_arrival) {
                job_start = released_jobs ? now : started;
                const auto first = released_jobs++ * rects.size();
                for (std::size_t index = first; index < first + rects.size(); ++index) {
                    enqueued[index] = job_start;
                    queue.push_back(index);
                }
                report("job_released", 0, {released_jobs, 0, 0});
            }
            const auto states = pool.snapshot();
            const auto target = pool.target_count();
            if (observed_target && target != observed_target) {
                if (target > observed_target) ++grows;
                else ++shrinks;
            }
            peak_target = std::max(peak_target, target);
            if (!options.quiet && observed_target != target)
                std::cout << "event=pool_target ms="
                          << std::chrono::duration<double, std::milli>(pv::Clock::now() - started).count()
                          << " workers=" << target << " queued=" << queue.size() << '\n';
            observed_target = target;
            for (const auto& worker : states) {
                if (queue.empty() || !worker.ready || worker.stopping || worker.assignment) continue;
                const auto index = queue.front();
                const auto tile = index % rects.size();
                const pv::Attempt attempt{index / rects.size() + 1, tile + 1, tries[index] + 1};
                if (!pool.dispatch(worker.pid, pv::make_tile(image, rects[tile], attempt, options.operation)))
                    throw std::logic_error("idle worker rejected task");
                ++tries[index];
                ++dispatched;
                assigned[index] = pv::Clock::now();
                waiting_ms += std::chrono::duration<double, std::milli>(assigned[index] - enqueued[index]).count();
                queue.pop_front();
                report("dispatch", worker.pid, attempt);
                if (failed[index] != pv::Clock::time_point{})
                    report("redispatch", worker.pid, attempt);
            }
            const auto dispatched_states = pool.snapshot();
            std::vector<pv::WorkerState> busy;
            std::size_t busy_count = 0;
            const auto fault_now = pv::Clock::now();
            for (const auto& worker : dispatched_states) {
                if (!worker.assignment || worker.stopping) continue;
                ++busy_count;
                // During delayed fault experiments, allow IPC to send the assigned task first.
                if (!options.delay.count() ||
                    fault_now - assigned[index_of(*worker.assignment)] >= std::min(5ms, options.delay / 2))
                    busy.push_back(worker);
            }
            peak = std::max(peak, busy_count);
            if (injected < options.faults && fault_now >= next_fault && !busy.empty()) {
                const auto& selected = busy[generator() % busy.size()];
                if (!pool.terminate_worker(selected.pid)) throw std::logic_error("fault target is unavailable");
                ++injected;
                next_fault = fault_now + options.fault_interval;
                report("terminate", selected.pid, *selected.assignment);
            }
            pool.sample_load(queue.size());
            auto events = pool.poll_once(poll_wait);
            for (auto& result : events.results) {
                const auto index = index_of(result.attempt);
                if (tries[index] != result.attempt.attempt_id || !tiles[index].pixels.empty())
                    throw std::logic_error("duplicate or stale demo result");
                tiles[index] = std::move(result.image);
                ++committed;
                if (failed[index] != pv::Clock::time_point{}) {
                    ++recovered;
                    recovery_ms += std::chrono::duration<double, std::milli>(
                        pv::Clock::now() - failed[index]).count();
                }
                report("result", result.pid, result.attempt);
                if (committed == released_jobs * rects.size()) {
                    const auto finished = pv::Clock::now();
                    active_seconds += std::chrono::duration<double>(finished - job_start).count();
                    next_arrival = finished + options.gap;
                    report("job_completed", 0, {released_jobs, 0, 0});
                }
            }
            for (const auto& exit : events.exits) {
                report("exit", exit.pid, exit.assignment.value_or(pv::Attempt{}));
                if (exit.reason == pv::ExitReason::scaled_down) continue;
                if (!exit.assignment)
                    throw std::runtime_error("unexpected idle or starting worker exit");
                const auto index = index_of(*exit.assignment);
                if (tries[index] != exit.assignment->attempt_id || !tiles[index].pixels.empty())
                    throw std::logic_error("unexpected exit assignment");
                if (tries[index] > options.faults + 3)
                    throw std::runtime_error("tile exhausted its demo retry budget");
                const auto now = pv::Clock::now();
                if (failed[index] == pv::Clock::time_point{}) failed[index] = now;
                enqueued[index] = now;
                queue.push_back(index);
                report("requeue", exit.pid, *exit.assignment);
                if (pool.snapshot().size() < pool.target_count())
                    report("replacement", pool.spawn_worker(), *exit.assignment);
            }
        }
        elapsed = std::chrono::duration<double>(pv::Clock::now() - started).count();
    }
    const auto cpu = cpu_seconds(RUSAGE_SELF) + cpu_seconds(RUSAGE_CHILDREN) - cpu_before;
    std::cout << "tiles=" << committed << " seconds=" << elapsed << " tiles_per_second="
              << committed / elapsed << " peak_busy=" << peak << " cpu_seconds=" << cpu
              << " cpu_percent=" << 100 * cpu / elapsed << " mean_queue_ms=" << waiting_ms / dispatched
              << " injected=" << injected << " recovered_tiles=" << recovered
              << " jobs=" << options.jobs << " active_seconds=" << active_seconds
              << " active_tiles_per_second=" << committed / active_seconds
              << " peak_target=" << peak_target << " grow_events=" << grows << " shrink_events=" << shrinks;
    if (recovered) std::cout << " mean_recovery_ms=" << recovery_ms / recovered;
    std::cout << '\n';
    if (injected != options.faults) throw std::runtime_error("not all requested faults were injected");
    pv::Image output;
    for (std::size_t job = 0; job < options.jobs; ++job) {
        std::vector<pv::Image> completed;
        completed.reserve(rects.size());
        for (std::size_t tile = 0; tile < rects.size(); ++tile)
            completed.push_back(std::move(tiles[job * rects.size() + tile]));
        output = pv::assemble_image(image.width, image.height, options.operation, completed);
        if (output.pixels != reference.pixels)
            throw std::runtime_error("job " + std::to_string(job + 1) + " differs from serial reference");
    }
    return output;
}
} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse(argc, argv);
        const auto image = input_image(options.input);
        const auto reference = pv::serial_image(image, options.operation);
        const auto worker = std::filesystem::canonical("/proc/self/exe").parent_path() / "pv_worker_process";
        const auto result = options.serial ? reference : parallel(options, image, reference, worker);
        if (result.width != reference.width || result.height != reference.height ||
            result.channels != reference.channels || result.pixels != reference.pixels)
            throw std::runtime_error("parallel pixels differ from serial reference");
        if (options.output != "-") {
            const auto encoded = pv::encode_png(result);
            std::ofstream output(options.output, std::ios::binary);
            output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
            output.close();
            if (!output) throw std::runtime_error("cannot write output PNG");
        }
        std::cout << "pixel_difference=0 output=" << options.output << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "demo: " << error.what() << '\n';
        return 1;
    }
}
