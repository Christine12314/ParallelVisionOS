#include "parallelvision/worker.hpp"

#include <algorithm>
#include <deque>
#include <fstream>
#include <iostream>
#include <random>
#include <set>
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
            "usage: pv_worker_demo INPUT|--sample gray|invert|blur OUTPUT.png "
            "[--serial|--dynamic] [--workers N] [--faults N] [--seed N] [--delay-ms N] [--quiet]");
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
            else if (flag == "--faults") options.faults = number(value, 100);
            else if (flag == "--seed") options.seed = number(value, UINT32_MAX);
            else if (flag == "--delay-ms") options.delay = std::chrono::milliseconds(number(value, 30000));
            else throw std::invalid_argument("unknown option: " + flag);
        }
    }
    if (!options.workers || (options.dynamic && options.workers != 4) ||
        (options.serial && (options.dynamic || options.faults || options.delay.count())))
        throw std::invalid_argument("incompatible worker options");
    return options;
}

pv::Image input_image(const std::string& path) {
    if (path == "--sample") {
        pv::Image image{1025, 769, 3, pv::Bytes(1025 * 769 * 3)};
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

pv::Image parallel(const Options& options, const pv::Image& image, const std::filesystem::path& executable) {
    const auto rects = pv::split_image(image.width, image.height);
    std::vector<pv::Image> tiles(rects.size());
    std::vector<std::uint64_t> tries(rects.size());
    std::deque<std::size_t> queue;
    for (std::size_t i = 0; i < rects.size(); ++i) queue.push_back(i);
    auto started = pv::Clock::now();
    double elapsed = 0;
    const double cpu_before = cpu_seconds(RUSAGE_SELF) + cpu_seconds(RUSAGE_CHILDREN);
    std::vector<pv::Clock::time_point> enqueued(rects.size(), started), failed(rects.size());
    std::size_t committed = 0, injected = 0, dispatched = 0, recovered = 0, peak = 0;
    double waiting_ms = 0, recovery_ms = 0;
    std::mt19937 generator(options.seed);
    {
        pv::WorkerPool pool(executable, options.workers, options.delay);
        if (options.dynamic) pool.enable_dynamic();
        auto report = [&](const char* event, pid_t pid, const pv::Attempt& attempt) {
            if (options.quiet) return;
            const auto ms = std::chrono::duration<double, std::milli>(pv::Clock::now() - started).count();
            std::cout << "event=" << event << " ms=" << ms << " pid=" << pid
                      << " job=" << attempt.job_id << " tile=" << attempt.tile_id
                      << " attempt=" << attempt.attempt_id << '\n';
        };
        std::size_t observed_target = 0;
        const auto deadline = started + 30s + options.delay * (rects.size() + options.faults);
        while (committed < tiles.size()) {
            if (pv::Clock::now() > deadline)
                throw std::runtime_error("demo timed out");
            const auto states = pool.snapshot();
            if (!options.quiet && observed_target != pool.target_count())
                std::cout << "event=pool_target ms="
                          << std::chrono::duration<double, std::milli>(pv::Clock::now() - started).count()
                          << " workers=" << pool.target_count() << '\n';
            observed_target = pool.target_count();
            for (const auto& worker : states) {
                if (queue.empty() || !worker.ready || worker.stopping || worker.assignment) continue;
                const auto index = queue.front();
                const pv::Attempt attempt{1, index + 1, tries[index] + 1};
                if (!pool.dispatch(worker.pid, pv::make_tile(image, rects[index], attempt, options.operation)))
                    throw std::logic_error("idle worker rejected task");
                ++tries[index];
                ++dispatched;
                waiting_ms += std::chrono::duration<double, std::milli>(
                    pv::Clock::now() - enqueued[index]).count();
                queue.pop_front();
                report("dispatch", worker.pid, attempt);
            }
            const auto dispatched_states = pool.snapshot();
            std::vector<pv::WorkerState> busy;
            for (const auto& worker : dispatched_states)
                if (worker.assignment && !worker.stopping) busy.push_back(worker);
            peak = std::max(peak, busy.size());
            if (injected < options.faults && !busy.empty()) {
                const auto& selected = busy[generator() % busy.size()];
                if (!pool.terminate_worker(selected.pid)) throw std::logic_error("fault target is unavailable");
                ++injected;
                report("terminate", selected.pid, *selected.assignment);
            }
            pool.sample_load(queue.size());
            auto events = pool.poll_once(25ms);
            for (auto& result : events.results) {
                const auto index = result.attempt.tile_id - 1;
                if (index >= tiles.size() || tries[index] != result.attempt.attempt_id ||
                    !tiles[index].pixels.empty())
                    throw std::logic_error("duplicate or stale demo result");
                tiles[index] = std::move(result.image);
                ++committed;
                if (failed[index] != pv::Clock::time_point{}) {
                    ++recovered;
                    recovery_ms += std::chrono::duration<double, std::milli>(
                        pv::Clock::now() - failed[index]).count();
                }
                report("result", result.pid, result.attempt);
            }
            for (const auto& exit : events.exits) {
                report("exit", exit.pid, exit.assignment.value_or(pv::Attempt{}));
                if (exit.reason == pv::ExitReason::scaled_down) continue;
                if (!exit.assignment)
                    throw std::runtime_error("unexpected idle or starting worker exit");
                const auto index = exit.assignment->tile_id - 1;
                if (tries[index] > options.faults + 3)
                    throw std::runtime_error("tile exhausted its demo retry budget");
                const auto now = pv::Clock::now();
                if (failed[index] == pv::Clock::time_point{}) failed[index] = now;
                enqueued[index] = now;
                queue.push_back(index);
                report("requeue", exit.pid, *exit.assignment);
                if (pool.snapshot().size() < pool.target_count()) pool.spawn_worker();
            }
        }
        elapsed = std::chrono::duration<double>(pv::Clock::now() - started).count();
    }
    const auto cpu = cpu_seconds(RUSAGE_SELF) + cpu_seconds(RUSAGE_CHILDREN) - cpu_before;
    std::cout << "tiles=" << committed << " seconds=" << elapsed << " tiles_per_second="
              << committed / elapsed << " peak_busy=" << peak << " cpu_seconds=" << cpu
              << " cpu_percent=" << 100 * cpu / elapsed << " mean_queue_ms=" << waiting_ms / dispatched
              << " injected=" << injected << " recovered_tiles=" << recovered;
    if (recovered) std::cout << " mean_recovery_ms=" << recovery_ms / recovered;
    std::cout << '\n';
    if (injected != options.faults) throw std::runtime_error("not all requested faults were injected");
    return pv::assemble_image(image.width, image.height, options.operation, tiles);
}
} // namespace

int main(int argc, char** argv) {
    try {
        const auto options = parse(argc, argv);
        const auto image = input_image(options.input);
        const auto reference = pv::serial_image(image, options.operation);
        const auto worker = std::filesystem::canonical("/proc/self/exe").parent_path() / "pv_worker_process";
        const auto result = options.serial ? reference : parallel(options, image, worker);
        if (result.width != reference.width || result.height != reference.height ||
            result.channels != reference.channels || result.pixels != reference.pixels)
            throw std::runtime_error("parallel pixels differ from serial reference");
        const auto encoded = pv::encode_png(result);
        std::ofstream output(options.output, std::ios::binary);
        output.write(reinterpret_cast<const char*>(encoded.data()), static_cast<std::streamsize>(encoded.size()));
        output.close();
        if (!output) throw std::runtime_error("cannot write output PNG");
        std::cout << "pixel_difference=0 output=" << options.output << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "demo: " << error.what() << '\n';
        return 1;
    }
}
