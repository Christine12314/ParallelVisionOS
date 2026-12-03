
#pragma once

#include "parallelvision/dispatch_loop.hpp"

#include <functional>
#include <optional>
#include <string>
#include <vector>

namespace pv {

// 一个作业的真实完成进度
struct JobProgress {
    std::size_t total_tiles = 0;
    std::size_t committed_tiles = 0;

    double percent() const noexcept;
};

// 记录故障恢复事件
struct RecoveryEvent {
    Clock::time_point time;
    std::string type;
    pid_t pid = 0;
    std::optional<Attempt> attempt;
    std::string detail;
};

enum class ResultDisposition {
    committed,  // 成功提交
    requeued,   // 提交失败，重新入队
    rejected    // 结果过期或不合法
};

class RecoveryController {
public:
    // 由外部提供图块持久化操作
    using Committer = std::function<bool(const TileResult&)>;

    explicit RecoveryController(DispatchLoop& loop, Committer committer);

    // 处理 Worker 返回的图块结果
    ResultDisposition on_result(TileResult&& result);

    // 处理 Worker 退出事件
    void on_worker_exit(const WorkerExit& exit);

    // 获取某个作业的真实进度
    JobProgress progress(std::uint64_t job_id) const;

    // 获取故障恢复事件记录
    const std::vector<RecoveryEvent>& events() const noexcept;

private:
    void record(std::string type, pid_t pid,
                std::optional<Attempt> attempt, std::string detail);

    void restore_worker_capacity();

    DispatchLoop& loop_;
    Committer committer_;
    std::vector<RecoveryEvent> events_;
};

} // namespace pv
