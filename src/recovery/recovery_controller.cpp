
#include "parallelvision/recovery_controller.hpp"

#include <stdexcept>
#include <utility>

namespace pv {

namespace {

std::string exit_reason_name(ExitReason reason) {
    switch (reason) {
        case ExitReason::process_exit: return "process_exit";
        case ExitReason::ipc_error: return "ipc_error";
        case ExitReason::terminated: return "terminated";
        case ExitReason::scaled_down: return "scaled_down";
    }
    return "unknown";
}

} // namespace

double JobProgress::percent() const noexcept {
    if (total_tiles == 0)
        return 0.0;

    return 100.0 * committed_tiles / total_tiles;
}

RecoveryController::RecoveryController(
    DispatchLoop& loop, Committer committer)
    : loop_(loop), committer_(std::move(committer)) {

    if (!committer_)
        throw std::invalid_argument("committer cannot be empty");
}

void RecoveryController::record(
    std::string type,
    pid_t pid,
    std::optional<Attempt> attempt,
    std::string detail) {

    events_.push_back({
        Clock::now(),
        std::move(type),
        pid,
        attempt,
        std::move(detail)
    });
}

ResultDisposition RecoveryController::on_result(TileResult&& result) {
    const auto attempt = result.attempt;
    const auto pid = result.pid;

    // 第一步：检查结果是否属于当前有效执行
    if (!loop_.scheduler().begin_commit(result)) {
        record("result_rejected", pid, attempt, "stale_or_invalid_result");
        return ResultDisposition::rejected;
    }

    // 第二步：尝试保存图块
    bool saved = false;
    std::string error;

    try {
        saved = committer_(result);
    } catch (const std::exception& e) {
        error = e.what();
    }

    // 第三步：保存成功，正式确认完成
    if (saved) {
        if (!loop_.scheduler().committed(attempt, Clock::now())) {
            throw std::logic_error("commit state transition failed");
        }

        record("tile_committed", pid, attempt, "success");
        return ResultDisposition::committed;
    }

    // 第四步：保存失败，重新进入原优先级队列
    if (!loop_.scheduler().retry(
            attempt, pid, Clock::now(), "commit_failed")) {
        throw std::logic_error("failed to requeue committing tile");
    }

    record(
        "commit_failed_requeued",
        pid,
        attempt,
        error.empty() ? "storage_returned_false" : error
    );

    return ResultDisposition::requeued;
}

void RecoveryController::on_worker_exit(const WorkerExit& exit) {
    const auto reason = exit_reason_name(exit.reason);

    // 主动缩容不是故障，不需要补充进程
    if (exit.reason == ExitReason::scaled_down) {
        record("worker_scaled_down", exit.pid, exit.assignment, reason);
        return;
    }

    // 如果 Worker 退出时仍然有未完成任务，重新入队
    if (exit.assignment) {
        const bool retried = loop_.scheduler().retry(
            *exit.assignment,
            exit.pid,
            Clock::now(),
            reason
        );

        if (retried) {
            record(
                "worker_exit_requeued",
                exit.pid,
                exit.assignment,
                reason
            );
        } else {
            record(
                "worker_exit_assignment_stale",
                exit.pid,
                exit.assignment,
                reason
            );
        }
    } else {
        record("worker_exit_no_assignment", exit.pid, std::nullopt, reason);
    }

    // 原 Worker 已被 B 回收，D 负责补足进程
    restore_worker_capacity();
}

void RecoveryController::restore_worker_capacity() {
    while (loop_.workers().size() < loop_.target_count()) {
        try {
            const auto pid = loop_.spawn_worker();

            record(
                "worker_replacement_spawned",
                pid,
                std::nullopt,
                "replacement_created"
            );
        } catch (const std::exception& e) {
            record(
                "worker_replacement_failed",
                0,
                std::nullopt,
                e.what()
            );

            // 避免启动失败时无限循环
            break;
        }
    }
}

JobProgress RecoveryController::progress(std::uint64_t job_id) const {
    const auto& jobs = loop_.scheduler().jobs();
    const auto it = jobs.find(job_id);

    if (it == jobs.end())
        throw std::out_of_range("job not found");

    return {
        it->second.tiles.size(),
        it->second.committed
    };
}

const std::vector<RecoveryEvent>&
RecoveryController::events() const noexcept {
    return events_;
}

} // namespace pv
