# D 第二周：跨服务端重启恢复交接

## 范围与事实来源

D 新增 `pv::recovery::RecoveryStore`，持久化路径为
`/jobs/<job_id>/recovery.json`，schema version 为 1。它只记录 D 的 attempt 历史和恢复事件，
使用 C 的 `oslab::fs::FileSystem::read()` / `write_atomic()` 保存 UTF-8 JSON；
不写入任何 C++ struct 原始内存，也不把 `steady_clock` 时间写盘。

C 的 `JobStorage::inspect_recovery()` 是 tile 是否已经提交的唯一事实来源。
它返回 `committed` 和 `missing` 的完整分类；检查遇到 corrupt 或 I/O 错误会抛出，
调用方必须停止该作业恢复，不能把错误当成 missing。D 的旧状态不能覆盖 C 的 committed 事实。

## A 的派发调用顺序

每个空闲 Worker 的任务按以下顺序派发：

1. `Scheduler::next(now)` 取得候选 Attempt N。
2. `RecoveryStore::reserve_attempt(N, system_clock::now())`，先持久化预留。
3. `WorkerPool::dispatch(pid, task)`。
4. dispatch 成功后调用 `Scheduler::dispatched(N, pid, selected, now)`。
5. `RecoveryStore::mark_dispatched(N, pid, system_clock::now())`。

**第 2 步失败时绝对不能执行第 3 步**，应将存储错误交给服务级错误处理并停止继续派发。
如果 `dispatch()` 返回 false，不调用 scheduler dispatch-transition 或 `mark_dispatched()`；
后续再次取得同一个候选 Attempt 时可以重复 reserve，reserve 对同一个 ID 幂等。

`mark_dispatched()` 若在 Worker 已成功接收任务后失败，A 不得继续正常派发或把任务当作未预留；
应进入 fail-safe / 停止处理并报告持久化故障。预留 N 已在 Worker 之前持久化，
重启后缺失 tile 会继续从 N+1 开始，因此旧 Worker 的 N 结果不会被误认成新 attempt。

## A 的重启调用顺序

1. C 以读写模式挂载镜像，文件系统完成 undo recovery；挂载/恢复失败则停止该镜像的恢复。
2. C 调用 `JobStorage::inspect_recovery(job_id)`。
3. D 调用 `RecoveryStore::load(job_id, manifest.tiles.size())` 并读取 `recovery.json`。
4. D 调用 `RecoveryStore::reconcile(storage_job, system_clock::now())`，按 C 的 tile 分类修正 D 历史并持久化修正。
5. A 调用 `Scheduler::resume_job(..., scheduler_tiles(recovery_state), steady_clock::now())`。
6. C 判定为 missing 的 tile 才进入 ready 队列，并从 `last_attempt + 1` 产生下一个 attempt。
7. C 判定为 committed 的 tile 保持 committed，永不重派。

`inspect_recovery()` 的 `std::nullopt` 表示没有已发布 manifest，应跳过该未发布作业；
它不是“所有 tile missing”。C 返回的 corrupt / io_error 或 `recovery.json` 损坏均必须保持错误状态，
不得调用 `resume_job()` 继续运行。RecoveryStore 的持久化异常也必须向上报告并阻止作业恢复/派发。

## D 公开头文件与 API

头文件：[`include/parallelvision/recovery_store.hpp`](../include/parallelvision/recovery_store.hpp)
命名空间/类：`pv::recovery::RecoveryStore`

- `explicit RecoveryStore(oslab::fs::FileSystem& filesystem)`：借用已挂载的 C 文件系统；
  相应的 `/jobs/<job_id>` 目录必须已由 `JobStorage` 创建。
- `static std::string path(std::uint64_t job_id)`：返回 D 状态文件路径。
- `static std::int64_t to_epoch_ms(WallClock::time_point)`：转成 system-clock Unix epoch 毫秒。
- `void reserve_attempt(Attempt, WallClock::time_point)`：新 ID 必须是该 tile 的下一序号；
  原子写入成功后返回，重复相同 ID 幂等。写失败抛出异常，调用方不得派发。
- `void mark_dispatched(Attempt, pid_t, WallClock::time_point)`：只允许更新已预留 ID，
  成功记录 PID、派发毫秒时间和 `outcome="running"`。
- `void finish_attempt(Attempt, pid_t, std::string outcome, WallClock::time_point)`：
  持久化结束毫秒时间及 outcome；相同结束记录可幂等重复，不同结束记录报错。
- `void append_event(std::uint64_t job_id, DurableRecoveryEvent)`：以事件 DTO 的 epoch 毫秒追加事件；
  `attempt` 可空，显式 job ID 用于把无 attempt 的进程/作业事件归档到正确文件。
- `void append_event(std::uint64_t job_id, WallClock::time_point, std::string type, pid_t,
  std::optional<Attempt>, std::string detail)`：system-clock 便捷入口，字段语义同上。
- `RecoveryState load(std::uint64_t job_id, std::size_t tile_count)`：缺文件返回指定数量的空历史、
  `last_attempt=0` tile 和空事件；已存在文件必须完整校验 schema、job/tile/attempt ID 与 JSON。
  损坏会抛 `FsError(ErrorCode::corrupt, ...)`；I/O 错误原样传播。
- `RecoveryState reconcile(const storage::RecoveryJob&, WallClock::time_point)`：要求 C 对每个 manifest tile
  恰好返回 committed 或 missing 之一；无效/不完整分类报 corrupt。C committed 会设置 committed、提升
  `last_attempt` 至至少 C 的 attempt，并修复未结束 D 记录为 `committed_recovered`。C missing 保留
  D 最大 attempt，并将未结束记录标为 `interrupted_by_restart`。结果和事件写盘后才返回。
- `std::vector<pv::RecoveredTile> scheduler_tiles(const RecoveryState&)`：将 reconciled 状态映射成 A
  `Scheduler::resume_job()` 接受的 `{committed, last_attempt}` DTO；只允许对成功 reconcile 的状态调用，
  未经 C 校验的 loaded 状态会抛 `std::logic_error`。

`WallClock` 是 `std::chrono::system_clock`。Durable 时间 JSON 字段为整数 Unix epoch milliseconds；
所有 `job_id`、`tile_id`、`attempt_id` 均为规范十进制字符串。`DurableAttemptRecord` 字段是
`id`、`pid`、`reserved_ms`、`dispatched_ms`、`ended_ms`、`outcome`；
`DurableRecoveryEvent` 字段是 `time_ms`、`type`、`pid`、可空 `attempt`、`detail`。
文件只保存每 tile 的 durable history / events，不持久化 D 的 committed 判断；每次重启均由 C 重新裁定。

## HTTP / Web 可用字段

reconciled `RecoveryState` 可供 A 构造 HTTP/API 快照：

- Tile：按 manifest 顺序映射的 `committed`、`last_attempt`；对应 history 可映射 `attempt_id`、`pid`、
  `reserved_ms`、`dispatched_ms`、`ended_ms` 和 `outcome`。
- Event：`time_ms`、`type`、`pid`、可空的 attempt 三元 ID 和 `detail`。
- D history 的 `reserved_ms` 是 wall-clock Unix epoch 毫秒；与 A 当前进程内基于 `steady_clock` 的相对时间
  不同。HTTP 若要统一时间轴，应明确字段单位/来源，不可把它伪装成 steady-clock 时间。

没有 dispatch 的预留记录 PID 为 0、`dispatched_ms`/`ended_ms` 为空、`outcome="reserved"`；
服务重启且 C 判定 missing 后会变成 `interrupted_by_restart`。缺失 Attempt 历史本身不含图像字节；
像素仍由 C `JobStorage` 管理。

## 权威优先级与失败处理

| C 检查结果 | D reconciliation | A 调度动作 |
|---|---|---|
| `committed`（有效 tile 记录） | committed=true；`last_attempt=max(D history, C attempt)`；修复未结束历史 | 保留已完成 tile，不入队 |
| `missing`（C 明确报告文件不存在） | committed=false；保留 D 最大 attempt；未结束记录结束为 interrupted | `resume_job()` 从 last+1 入队 |
| corrupt / I/O error / 分类不全或矛盾 | 抛错；不生成空状态或 missing | 标记恢复失败，停止该作业恢复 |

特别是 tile 文件已经 durable 而 D 尚未 `finish_attempt()` 时，C 的有效 committed 记录胜过 D 的
reserved/running 历史；反过来，D 有旧 running 但 C 明确 missing 时，D 保留 Attempt 消耗记录，
调度器只分配更大的 Attempt ID。

本交付只提供持久化接口、reconcile、真实存储恢复测试和调用契约；**没有修改 A 的
`server_main.cpp` / `dispatch_loop.cpp`，A 仍需按以上顺序接入调用点和服务级错误处理。**
