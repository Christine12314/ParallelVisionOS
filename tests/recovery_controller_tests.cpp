
#include "parallelvision/recovery_controller.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <iostream>
#include <map>
#include <stdexcept>
#include <thread>

#include <utility>
#include <vector>

using namespace std::chrono_literals;
using namespace pv;

namespace {

void check(bool condition, const char* message) {
    if (!condition)
        throw std::runtime_error(message);
}

} // namespace

void check_worker_exit_racing_with_result(const char* executable);

int main(int argc, char** argv) {
    try {
        check(argc == 2, "worker executable argument required");

        // 启动四个真实 Worker，设置处理延迟方便注入故障
        DispatchLoop loop(argv[1], Policy::priority, 120ms);
        auto& scheduler = loop.scheduler();

        const Image input{
            513, 257, 3,
            Bytes(513 * 257 * 3, 31)
        };

        scheduler.submit(
            1, Priority::normal, Operation::blur,
            input.width, input.height, Clock::now()
        );

        // 临时内存提交适配器：
        // 图块第一次提交失败时模拟存储故障，下一次成功。
        std::map<std::uint64_t, Image> committed_tiles;
        std::map<std::uint64_t, int> commit_attempts;
        std::map<std::uint64_t, TileResult> committed_results;

        RecoveryController controller(
            loop,
            [&](const TileResult& result) {
                auto& count = commit_attempts[result.attempt.tile_id];
                ++count;

                if (result.attempt.tile_id == 2 && count == 1)
                    return false;

                committed_results[result.attempt.tile_id] = result;
                return committed_tiles.emplace(
                    result.attempt.tile_id,
                    result.image
                ).second;
            }
        );

        const auto source = [&](std::uint64_t) -> const Image& {
            return input;
        };

        const auto on_result = [&](TileResult&& result) {
            controller.on_result(std::move(result));
        };

        const auto on_exit = [&](const WorkerExit& exit) {
            controller.on_worker_exit(exit);
        };

        // 第一次派发：让四个 Worker 开始工作
        loop.step(0ms, source, on_result, on_exit);

        // 先提交至少一个图块，后续故障不能使已提交图块重新执行。
        const auto first_commit_deadline = Clock::now() + 5s;
        while (Clock::now() < first_commit_deadline &&
               controller.progress(1).committed_tiles == 0) {
            loop.step(20ms, source, on_result, on_exit);
        }
        check(controller.progress(1).committed_tiles > 0,
              "no tile committed before worker failure");

        std::vector<std::uint64_t> committed_before_failure;
        const auto& initial_tiles = scheduler.jobs().at(1).tiles;
        for (std::size_t i = 0; i < initial_tiles.size(); ++i) {
            if (initial_tiles[i].state == TileState::committed)
                committed_before_failure.push_back(i + 1);
        }
        check(!committed_before_failure.empty(),
              "committed tiles were not recorded before failure");

        // 找到一个正在工作的 Worker
        const auto workers = loop.workers();

        const auto busy = std::find_if(
            workers.begin(), workers.end(),
            [](const WorkerState& worker) {
                return worker.assignment &&
                       worker.assignment->tile_id != 2;
            }
        );

        check(busy != workers.end(), "no busy worker found");

        const auto failed_attempt = *busy->assignment;
        const auto failed_pid = busy->pid;

        // 注入故障：终止一个忙碌 Worker
        check(
            loop.terminate_worker(failed_pid),
            "failed to terminate worker"
        );

        // 持续调度，等待全部图块提交成功
        const auto deadline = Clock::now() + 10s;

        while (Clock::now() < deadline) {
            const auto progress = controller.progress(1);

            if (progress.committed_tiles == progress.total_tiles)
                break;

            loop.step(20ms, source, on_result, on_exit);
        }

        // 检查真实完成进度
        const auto progress = controller.progress(1);

        check(progress.total_tiles == 6, "unexpected tile count");
        check(progress.committed_tiles == 6, "not all tiles committed");
        check(std::abs(progress.percent() - 100.0) < 0.001,
              "progress is not 100 percent");

        // 检查 Worker 故障后的重新执行
        const auto& job = scheduler.jobs().at(1);
        const auto& killed_tile =
            job.tiles.at(failed_attempt.tile_id - 1);

        check(killed_tile.history.size() == 2,
              "failed tile was not retried");

        check(
            killed_tile.history[0].outcome == "terminated",
            "original attempt was not recorded as terminated"
        );

        check(
            killed_tile.history[1].id.attempt_id ==
                failed_attempt.attempt_id + 1,
            "retry did not receive a new attempt ID"
        );

        check(
            killed_tile.history[1].outcome == "committed",
            "retried tile did not commit"
        );

        // 检查存储失败后的重试
        const auto& storage_failed_tile = job.tiles.at(1);

        check(
            storage_failed_tile.history.size() == 2,
            "storage failure was not retried"
        );

        check(
            storage_failed_tile.history[0].outcome == "commit_failed",
            "storage failure was not recorded"
        );

        check(
            storage_failed_tile.history[1].outcome == "committed",
            "storage retry did not succeed"
        );

        for (const auto tile_id : committed_before_failure) {
            const auto& tile = job.tiles.at(tile_id - 1);
            check(tile.history.size() == 1 &&
                      tile.history.front().outcome == "committed",
                  "a tile committed before failure was re-executed");
            check(commit_attempts.at(tile_id) == 1,
                  "a previously committed tile was submitted twice");
        }

        // A duplicate current result and a result from the killed attempt
        // must both be rejected without reaching persistent storage again.
        const auto commits_before_replay = committed_tiles.size();
        auto duplicate_result = committed_results.at(1);
        check(controller.on_result(std::move(duplicate_result)) ==
                  ResultDisposition::rejected,
              "duplicate committed result was accepted");

        auto stale_result = committed_results.at(failed_attempt.tile_id);
        stale_result.attempt = failed_attempt;
        stale_result.pid = failed_pid;
        check(controller.on_result(std::move(stale_result)) ==
                  ResultDisposition::rejected,
              "stale attempt result was accepted");
        check(committed_tiles.size() == commits_before_replay,
              "duplicate or stale result reached storage");

        // 检查进程池恢复到四个 Worker
        check(
            loop.workers().size() == loop.target_count(),
            "worker pool was not restored"
        );

        const auto replacement_found = std::any_of(
            controller.events().begin(),
            controller.events().end(),
            [](const RecoveryEvent& event) {
                return event.type == "worker_replacement_spawned";
            }
        );

        check(replacement_found, "replacement worker was not recorded");

        // 按图块编号顺序拼接最终图片
        std::vector<Image> tiles;

        for (const auto& [tile_id, image] : committed_tiles)
            tiles.push_back(image);

        const auto output = assemble_image(
            input.width, input.height,
            Operation::blur, tiles
        );

        // 与串行参考结果进行逐像素比较
        const auto reference = serial_image(input, Operation::blur);

        check(
            output.pixels == reference.pixels,
            "recovered image differs from serial reference"
        );

        std::cout << "Worker failure recovery: PASS\n";
        std::cout << "Storage retry: PASS\n";
        std::cout << "Worker replacement: PASS\n";
        std::cout << "Progress: " << progress.committed_tiles
                  << "/" << progress.total_tiles
                  << " (" << progress.percent() << "%)\n";
        std::cout << "Final image verification: PASS\n";

        check_worker_exit_racing_with_result(argv[1]);

    } catch (const std::exception& error) {
        std::cerr << "Recovery test failed: "
                  << error.what() << '\n';
        return 1;
    }

    return 0;
}

void check_worker_exit_racing_with_result(const char* executable) {
    DispatchLoop loop(executable, Policy::priority, 120ms);
    auto& scheduler = loop.scheduler();
    const Image input{1, 1, 3, Bytes(3, 73)};
    scheduler.submit(2, Priority::normal, Operation::gray, 1, 1, Clock::now());

    std::map<std::uint64_t, Image> committed_tiles;
    RecoveryController controller(
        loop,
        [&](const TileResult& result) {
            return committed_tiles.emplace(
                result.attempt.tile_id,
                result.image
            ).second;
        }
    );

    const auto source = [&](std::uint64_t) -> const Image& { return input; };
    const auto on_result = [&](TileResult&& result) {
        controller.on_result(std::move(result));
    };
    const auto on_exit = [&](const WorkerExit& exit) {
        controller.on_worker_exit(exit);
    };

    loop.step(0ms, source, on_result, on_exit);
    const auto workers = loop.workers();
    const auto busy = std::find_if(
        workers.begin(), workers.end(),
        [](const WorkerState& worker) { return worker.assignment.has_value(); }
    );
    check(busy != workers.end(), "race test has no busy worker");
    const auto pid = busy->pid;
    loop.step(0ms, source, on_result, on_exit);

    // Let the real worker produce its result, then kill it before the event
    // loop polls. B must report both the buffered result and the real exit.
    std::this_thread::sleep_for(700ms);
    check(::kill(pid, SIGKILL) == 0, "failed to kill race-test worker");
    std::this_thread::sleep_for(50ms);

    bool in_step = false;
    bool result_in_step = false;
    bool exit_in_step = false;
    const auto race_on_result = [&](TileResult&& result) {
        result_in_step = in_step;
        controller.on_result(std::move(result));
    };
    const auto race_on_exit = [&](const WorkerExit& exit) {
        exit_in_step = in_step;
        controller.on_worker_exit(exit);
    };
    in_step = true;
    loop.step(100ms, source, race_on_result, race_on_exit);
    in_step = false;
    check(result_in_step && exit_in_step,
          "result and WorkerExit were not delivered in the same event-loop step");

    const auto& tile = scheduler.jobs().at(2).tiles.front();
    check(tile.history.size() == 1,
          "worker exit raced with result but the tile was retried");
    check(tile.state == TileState::committed &&
              tile.history.front().outcome == "committed",
          "race test did not commit the buffered worker result");
    check(controller.progress(2).committed_tiles == 1,
          "race-test result was not counted exactly once");

    const auto no_assignment_exit = std::any_of(
        controller.events().begin(),
        controller.events().end(),
        [](const RecoveryEvent& event) {
            return event.type == "worker_exit_no_assignment";
        }
    );
    check(no_assignment_exit,
          "real WorkerExit after a result did not have an empty assignment");
    check(loop.workers().size() == loop.target_count(),
          "race-test worker capacity was not restored");
}
