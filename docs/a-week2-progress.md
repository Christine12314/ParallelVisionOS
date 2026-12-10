# A 第二周进度与交接（2026-12-05）

## 已完成：Aging 可选调度模式

正式服务新增 `PV_SCHEDULE_POLICY=aging`。默认仍为严格 Priority 基础验收模式；其他可选值为 `fcfs`、`sjf`。Aging 阈值由 `PV_AGING_AFTER_MS` 指定，默认 2000 ms，可设置 1–300000 ms。服务启动时读取配置，不修改 HTTP、Worker IPC 或存储接口。

验证使用 Ubuntu 24.04 WSL2 的 Release 构建、真实 HTTP 服务和四个真实 Worker。先使普通作业占满四个 Worker，并留下普通图块在就绪队列；等待超过 100 ms 后提交高优先级作业。管理员状态接口显示较早入队的普通图块排在新高优先级图块前，两份作业最终均完成。普通/高优先级基础行为及同级 FIFO 由既有调度测试覆盖。全套 CTest 为 **9/9**。复现命令：

```bash
cmake --build build-ab --parallel 1
ctest --test-dir build-ab --output-on-failure -j1
ctest --test-dir build-ab -R '^week1_http_e2e$' -V
```

## Priority 与 Aging 的受控队列实验

[实验脚本](../scripts/a_schedule_http_benchmark.py) 从真实 HTTP 上传四个作业，经过 C 的镜像存储、B 的四进程池、D 的结果提交和 A 的调度状态；每轮使用新镜像，按同一顺序提交高优先级、普通、高优先级、高优先级作业。四个 Worker、固定图像尺寸和像素、300 ms Aging 阈值、每图块 150 ms 演示延迟；Priority 与 Aging 各运行三轮。脚本逐图块检查仅有一次有效提交，从服务端 attempt 时间记录计算首次派发等待、作业周转和最大图块等待。[原始 CSV](evidence/a-week2-http-aging.csv) 共 24 行。

| 指标 | Priority | Aging |
| --- | ---: | ---: |
| 普通作业首次等待中位数 | 2190 ms | 327 ms |
| 普通作业周转中位数 | 2526 ms | 646 ms |
| 高优先级作业平均首次等待 | 535.7 ms | 597.0 ms |

普通作业在 Aging 下提前获得 Worker，高优先级等待有所增加，符合该队列规则的取舍。该实验使用演示延迟来稳定制造积压，策略顺序固定，样本为每策略三轮；结果只证明此负载下的行为。正式零演示延迟性能实验以及持续高优先级到达的饥饿边界分析仍需另做。复现：

```bash
python3 scripts/a_schedule_http_benchmark.py \
  build-ab/src/server/pv_server build-ab/src/worker/pv_worker_process \
  build-ab/mkfs docs/evidence/a-week2-http-aging.csv
```

## 已完成：恢复队列的调度层入口

新增 `Scheduler::resume_job()`，输入必须是恢复适配层确认过的 manifest 图块矩形、每块的有效提交标志和最后 attempt 编号。入口保留有效提交图块，只将缺失图块加入原优先级队列，并从持久化 attempt 编号继续派发。单元测试检查部分提交保留、高优先级恢复作业入队顺序、Attempt ID 递增和旧 attempt 拒绝。

此段记录的是 12 月 5 日的阶段状态。12 月 8 日已接入正式服务，见文末“与 D 的恢复闭环”。

## 已完成：真实 HTTP 零延迟策略对比

[实验脚本](../scripts/a_schedule_http_benchmark.py) 使用四客户端并发上传固定负载，通过真实 HTTP、C 磁盘镜像、四个 Worker 和 D 提交链路运行 Priority、FCFS、SJF、Aging，每策略三轮。演示延迟设为零；四个任务按 0/35/70/105 ms 计划提交，脚本另记录实际 HTTP 调用起始和服务端首次入队时间。轮换策略运行次序，每块检查只有一次提交。输入固定为高优先级 gray 513×257、普通 blur 513×257、高优先级 gray 1537×1025、高优先级 invert 1025×513；Aging 阈值 50 ms。[CSV 原始数据](evidence/a-week2-http-zero-delay.csv)。

| 策略 | 普通作业首次等待中位数 | 普通作业周转中位数 | 普通作业最大图块等待 |
| --- | ---: | ---: | ---: |
| Priority | 359 ms | 401 ms | 421 ms |
| FCFS | 127 ms | 195 ms | 170 ms |
| SJF | 115 ms | 419 ms | 401 ms |
| Aging | 126 ms | 169 ms | 155 ms |

这些是小型固定负载、三轮测量的端到端观测值；HTTP、PNG 编码、磁盘 I/O 和操作系统调度均计入时间，策略间差异不能当作对任意负载的性能排名。该有限负载不能证明持续高优先级输入下绝无饥饿；另有调度单元测试持续提交高优先级图块，验证 Aging 阈值到达后旧普通图块能先于新高优先级图块派发。复现命令：

```bash
python3 scripts/a_schedule_http_benchmark.py SERVER WORKER MKFS OUTPUT.csv --aging-ms 50
```

## 已完成：并发 HTTP 压力验收

[压力脚本](../scripts/a_http_load.py) 使用 2、4、8 个独立会话；每客户端顺序提交三张相同 513×257 图片，三轮共 **126 个作业**。每个作业轮询真实状态并下载 PNG，与串行参考逐字节比较；同时检查作业 ID 唯一、账号任务列表隔离和跨账号下载返回 404。[原始 CSV](evidence/a-week2-http-load.csv) 记录每个作业的上传时间、端到端完成时间和结果 SHA-256。

这项结果证明本机 Release 构建下的并发正确性，不代替目标部署环境的长时间压力、吞吐上限或资源稳定性测试。复现：

```bash
python3 scripts/a_http_load.py SERVER WORKER MKFS WORKER_DEMO OUTPUT.csv
```

## C 已确认的恢复契约（2026-12-07）

1. A 以读写模式挂载镜像，等文件系统自动恢复成功再调用 `JobStorage::inspect_recovery(job_id)`。挂载或文件系统恢复失败，停止恢复该镜像上的队列。
2. C 先持久化回滚日志，再更新数据与元数据；同步镜像后删除日志并同步日志所在目录才算提交。重启时日志仍在则回滚。首次写入中断且回滚后的图块文件不存在，才会进入 `missing`。
3. 无 manifest 的作业视为尚未发布，跳过。有 manifest 则须验证版本、作业 ID、图块布局及原图长度和摘要。图块文件通过身份、坐标、尺寸、通道、长度和校验和验证才进入 `committed`，并返回已提交的 Attempt ID。文件存在但校验失败或读取报错，A 不得按缺块重派。
4. 已有完整图块且 `result.png` 与 `result.json` 完成标记的长度、摘要一致时，结果才就绪。图块齐全但完成标记尚未发布时，从已有图块重新拼接并保存结果，不重新派发图块。
5. 对于可恢复的部分完成作业，A 用 `committed` 恢复完成状态，只对 `missing` 重新入队。缺失图块此前是否已经派发、用到哪个 Attempt ID，由 A/D 的持久记录提供；不能从 C 的缺失列表推断。

C 的实现已推送到 `feat/c-week1`（`13d80e0`）。A 的正式服务启动时已接入 `inspect_recovery()`：未发布作业跳过，检查报错的作业记录错误且不入队。图块齐全但完成标记缺失时，服务直接调用 `finalize()` 补写；HTTP 回归测试通过移除完成标记验证启动后可以下载与串行参考一致的 PNG，且未新建图块执行记录。

D 的实现已在 12 月 8 日推送，以下接入记录取代此处的待办状态。

## 与 D 的恢复闭环（2026-12-08）

A 已合入 `feat/d-week2` 的 `14cc416` 并在正式服务中接入 `RecoveryStore`。派发顺序为：调度器取候选、持久化预留 Attempt、交给 Worker、推进调度状态、持久化 Worker PID 和运行状态。预留写入失败时不派发；派发后的持久化失败会使服务停止，避免继续使用不确定的 Attempt 状态。图块提交、提交失败与 Worker 异常退出会写入 durable 执行历史；与作业有关的恢复事件也写盘。

重启时先由 C 挂载和检查镜像，再由 D 载入并与 C 的 `committed`/`missing` 分类对账，最后用 `Scheduler::resume_job()` 恢复队列。C 已提交图块保持完成，仅明确缺失的图块重派，Attempt ID 从持久化最大值继续。图块齐全但最终完成标记缺失时调用 C 的 `finalize()` 补写。损坏或无法读取的作业不会被当作缺失图块重派。HTTP 图块历史和管理员恢复事件包含重启前记录；持久化时间使用独立的 `*_epoch_ms` 字段，页面按本地日期时间展示。

Ubuntu 24.04 WSL2 Release 构建通过。CTest **11/11**：新增 HTTP 端到端用例强制杀死服务进程，确认已完成作业保持可下载、未完成作业的四个图块从 Attempt 2 续跑、历史保留 Attempt 1 的 `interrupted_by_restart`、最终 PNG 与串行参考逐字节一致。C 的存储崩溃恢复与 D 的独立恢复测试也通过。复现：

```bash
cmake --build build-ab --parallel 1
ctest --test-dir build-ab --output-on-failure -j1
```

## 12 月 9 日补充验收与全组集成

服务异常退出测试已扩展为同一作业的混合图块状态：等待部分图块持久提交、另一些图块正在执行时强制终止服务。重启后，已提交图块保留原 Attempt，运行中且未提交的图块以递增 Attempt 重派；最终 PNG 与串行参考逐字节一致。WSL 系统时间短暂回调曾触发 D 历史校验失败；A 现以启动时的墙钟锚点加单调时钟间隔生成持久化时间，避免同一服务进程内的时间倒退。D 的重启对账也将结束时间夹在此前派发时间之后，新增回归检查墙钟回调后恢复文件仍可读取。

已合入 B 第二周交付 `f4f3c49` 的实验入口、脚本和原始证据。正式服务新增可选 `PV_DYNAMIC_WORKERS=1`，每轮派发后把剩余就绪图块数交给 B 的动态池采样；默认仍为固定四进程。HTTP 回归增加动态扩容、空闲缩容和最终 PNG 校验。

最终 Ubuntu 24.04 WSL2 Release 构建的整套 CTest 为 **12/12 通过**，新增 B 的 `worker_experiment_smoke`，其余包括 HTTP、C 存储崩溃恢复、D 重启状态和 A 调度测试。

在这份 A/B/C/D 集成构建上，使用默认固定四进程和零演示延迟重跑 [126 作业 HTTP 压力验收](evidence/a-week2-http-load-integrated.csv)：2、4、8 个客户端各三轮，共九个独立镜像；全部作业成功下载并与串行参考逐字节一致，所有输出 SHA-256 相同，作业 ID 唯一，跨账号下载被拒绝。脚本会轮询真实进度并保留每个作业的上传及完成耗时。复现：

```bash
python3 scripts/a_http_load.py build-ab/src/server/pv_server \
  build-ab/src/worker/pv_worker_process build-ab/mkfs \
  build-ab/src/worker/pv_worker_demo \
  docs/evidence/a-week2-http-load-integrated.csv
```

无作业归属的 Worker 退出事件无法写入按作业存储的 `recovery.json`，仅在当前进程的管理员事件流显示。全组统一环境的现场演示仍需全员执行。

## 主分支交接

上述 A/B/C/D 集成提交 `3375ea6` 已同时推送到 `feat/a-week1` 和 `main`。主分支对应同一份通过 12 项 CTest 与 126 作业压力验收的源码。后续若 B、C、D 增补第二周故障注入或展示内容，应从该主分支继续合入并重跑相应验收。

## 12 月 10 日：D 的最终故障注入交付

已合入 D 的 `feat/d-week2-final`（`40e6006`）。[独立故障注入脚本](../scripts/d_server_fault_injection.py) 用正式 HTTP 服务、Worker、独立临时磁盘镜像，在 Worker 执行中和部分图块已提交两种阶段强制终止其启动的服务进程。重启后核对已提交图块未重跑、运行中图块的 Attempt ID 递增及中断历史、最终 PNG 与串行参考逐字节一致。[实验说明](d-week2-recovery-experiment.md)与[四轮原始数据](evidence/d-week2/recovery.csv)由 D 提供；两轮各场景的恢复耗时约为 7.1–7.3 秒。

A 在当前集成构建上复测：`d_server_fault_injection` 专项通过，Ubuntu 24.04 WSL2 Release 的整套 CTest **13/13 通过**。这是本机故障注入与恢复的验证；全组统一环境的现场演示仍待执行。此前 126 作业压力结果使用相同的运行时代码，本次新增内容仅为脚本、文档和 CTest 注册。

`feat/a-week1` 与 `main` 已更新至本次集成提交。复现：

```bash
cmake -S . -B build-ab -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-ab --parallel 1
ctest --test-dir build-ab --output-on-failure -j1
```
