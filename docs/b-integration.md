# B 模块与 A C D 的接口

本分支公开 CMake 目标 `pv_worker` 和头文件 [parallelvision/worker.hpp](../include/parallelvision/worker.hpp)。
服务端链接库，并在部署时提供独立的 `pv_worker_process` 绝对路径。Linux glibc 2.34+
用于启动时关闭子进程的多余描述符，Ubuntu 24.04 满足此要求。Worker 继承标准输入输出和 IPC fd 3。

本次交接以已整合 A/C/D 的 `feat/a-week1@6c1ebfe` 为基线。B 第二周增加实验入口、
日志和用例，现有 Worker API、IPC 帧、备份格式保持兼容。基线已接通上传、持久化与下载，
并提供带作业授权的图块 PNG 接口 `GET /api/jobs/{job_id}/tiles/{tile_id}/pixels`。

## A 调度与 Worker 池

由服务端的单一调度事件循环持有 `WorkerPool`。HTTP 线程将终止、提交等请求投递给这个循环。
建池后等四个 Worker 报就绪再进入基础演示，保持默认固定池。OpenCV 初始化失败或子进程启动失败属于服务端启动故障，
应记录并限制重试次数。进程运行期间禁止另一处对 B 的 PID 调用 `waitpid`，也不应忽略 SIGCHLD 或开启 SA_NOCLDWAIT。

| B 提供 | A 调用时机和处理 |
| --- | --- |
| `WorkerPool(executable, 4, delay)` | 默认四进程，`delay=0ms`。演示时可增大延迟以便观察忙碌状态。 |
| `snapshot()` | 返回 PID、ready、stopping 和可选 assignment。仅 `ready && !stopping && !assignment` 可领取任务。 |
| `make_tile(image, rect, attempt, op)` | 由已解码原图和 manifest 坐标抽取像素与 halo。A 为每次派发生成新 attempt ID。 |
| `dispatch(pid, task)` | 成功即记录 PID、dispatch 时间和 RUNNING。若返回 false，任务仍保留在原队列位置。参数非法会抛异常。 |
| `poll_once(timeout)` | 调度循环周期调用，例如 20ms。先把 results 交给 D，再把 exits 交给 D。处理完一批后再派发。 |
| `enable_dynamic(policy)`、`sample_load(ready_count)` | 可选扩展。在按优先级派发后传入两条就绪队列剩余图块总数，按同一时钟采样。 |

正式 `DispatchLoop` 已在主线接通动态池，服务端设置 `PV_DYNAMIC_WORKERS=1` 即启用，
未设置时保持固定四进程。A 继续在结果、退出处理及派发后调用
`sample_load(scheduler.ready_count(), Clock::now())`，传入尚未派发的图块数。
2026-12-10 的 B 优化改为 20ms 采样、连续 2 次、200ms 冷却；扩容还需确认积压耗时足以
抵偿实测启动成本，可一次从 4 增至 8。空闲进程保温 1000ms 后才回收，始终保留至少 4 个，
不会终止忙碌 Worker。详细参数、适用范围与实测结果见 [动态进程池优化](b-dynamic-pool.md)。
显式上限仍为 4～8；未指定时按当前 CPU affinity 限制到 4～8。前端应显示实际状态，不能假定每次只增减 1 个。

高优先级优先、同级 FIFO、按图块非抢占、重派时保留原优先级由 A 实现。A 管理唯一的作业和任务状态。
同一 tile 的 attempt ID 必须递增。三种 ID 均为非零 `uint64_t`。如 A 对外使用字符串 ID，内部须维护稳定映射。
内部图块编号建议是 `split_image` 返回顺序的 1-based 下标，坐标以左上角为原点，按行从左往右。
真实 PID 只描述当前存活的本机子进程。Web 端的 ID 如果可能超出 JS 安全整数范围，按十进制字符串传输。

## C 图像存储和备份

服务端通过 C 的文件系统保存原图、manifest、已提交 tile 和最终 PNG。B 只接收字节和内存像素。
用 `decode_image(bytes)` 读取源文件编码，规范化为 8 位 BGR，忽略 EXIF 旋转和 alpha。单份编码最大 64 MiB，
每边不超过 16384，解码后像素不超过 32 Mi。服务端在接受上传前还应设置请求体上限并配置 OpenCV 解码上限，例如在
启动前将 `OPENCV_IO_MAX_IMAGE_PIXELS` 设为 `33554432`。解码失败、文件系统空间不足都应由服务端返回可诊断的错误。

现有 C 使用 `/jobs/<job_id>/input.bin` 原样保存编码数据，并记录 manifest 中的 `input_encoding`
与 SHA-256。其他文件为 `manifest.json`、`tiles/<tile_id>.bin` 和 `result.png`。
通过 `JobStorage::create_job/read_source/store_tile/read_tile/finalize/read_result` 接入，
存储记录由 C 验证 ID、坐标和摘要。Manifest 至少包含原图宽高、操作、版本、图块编号及矩形。
像素无填充，逐行存放，灰度 1 通道，其余 BGR 3 通道。IPC 帧为 B 的传输细节，磁盘格式独立演进。

当每个图块均经 D 验证且经 C 原子提交后，以 manifest 顺序读取已提交图块，用
`assemble_image(width, height, op, images)` 拼成整图，再用 `encode_png` 编码。
最终 PNG 写入 C 成功后才由 A 标记作业完成并开放下载。失败时保留已提交图块，发布失败状态或重试。
拼接 API 校验数量、尺寸和通道，无法识别相同尺寸的图块互换，读取时仍须校验记录的身份与坐标。

离线备份命令示例，路径请替换为测试镜像：

```bash
python3 scripts/disk_backup.py backup --offline disk.img disk.pvb
python3 scripts/disk_backup.py restore --offline disk.pvb disk.img
```

C 负责停服前同步且关闭镜像，备份与恢复期间不得有进程打开镜像写入。工具要求恢复到已存在、同容量的普通文件。
备份文件包含长度和 SHA-256，发布前重新校验，已存在的备份不会被覆盖。恢复命令校验并同步暂存副本后替换目标；
命令会覆盖指定测试镜像的内容。C 联调时备份之前保留原图和最终图像的参考哈希，恢复后重新挂载并逐项检查
目录、已提交图块和结果 PNG。停服声明及字节校验无法确定 inode 或块分配结构本身有效。

## D 结果提交故障恢复与可视化

- `TileResult` 提供 `attempt`、`pid`、核心尺寸、通道和像素。B 已检查 IPC 帧完整性和当前分派的形状。
  D 仍需对照 A 的当前 assignment、attempt 代次、manifest 及提交记录拒绝重复、过期和尺寸不匹配的结果。
- D 校验通过后写入 C。原子写成功才提交状态并发布真实像素，失败由 D 调用 A 的恢复路径。只有结果事件约等于
  `on_result`，新就绪及重返空闲由 `snapshot()` 表达，A 可在本轮立即观察。
- `WorkerExit` 提供 PID、原 assignment（可能为空）、原始 `waitpid` 状态，以及 `process_exit`、
  `ipc_error`、`terminated` 或 `scaled_down`。诊断信号或退出码时先用 `WIFSIGNALED` 或
  `WIFEXITED` 再取值。先处理同轮结果，然后处理退出。已交给 D 的结果会释放 B 的 assignment。
  此时如 C 写入失败，即使退出事件的 assignment 为空，D 仍需要按该结果的 attempt 把图块交还 A。
- `terminate_worker(pid)` 只作用于本池登记的忙碌 Worker，管理员鉴权仍由 A/D 负责。接口返回成功后，
  以随后的退出事件作为重派依据。终端外部 kill 也由同一个回收出口检测。
- 异常退出后检查对应 attempt 是否依然当前且未提交。需要重派时以原优先级重新入队，由 A 分配新 attempt。
  若进程数低于 `target_count()`，由 D 调用 `spawn_worker()` 补足。主动缩容不补进程。若重启失败带
  退避地重试，并保留错误状态。建议限制每块的最大失败次数，避免坏任务无限耗尽 Worker。
- D 的历史以 A 记录的 dispatch 时间、完成或退出时间、pid、attempt 和结果为准。只有 C 已提交的像素可画入完成区。
  集成基线通过授权的 PNG 接口提供预览，前端统一按后端提交状态刷新。
- 若将自动注入接入正式服务，应由 A/D 的管理员入口投递到同一事件循环，在当前快照中选择带 assignment
  且尚未停止的 Worker，再调用 `terminate_worker(pid)`。B 的实验入口已提供固定随机种子、次数及节流间隔，
  它仅操作自身 Worker，正式服务器可复用这套选取约束。恢复动作由 D 的控制器处理。
- 崩溃一致性日志重放、服务进程异常退出后的未完作业续跑属于 A/C/D 的第二周联调范围。
  B 可继续按原接口提供图块计算与退出事件，队列和尝试编号应由 A/D 从持久状态重建。

## 联调顺序

1. A 接入固定池并核对同一时刻四个不同的忙碌 PID，高优先级在下一次派发优先领取，同级 FIFO。
2. C 通过测试镜像保存并重读原图、图块和最终 PNG。验证满盘与重启后未完成部分的状态。
3. D 分别用管理员终止和终端 kill 终止一个忙碌 Worker。保存原 attempt 退出、重排和新 attempt 派发记录，
   验证其他已提交图块不重算，最终 PNG 与串行参考逐像素一致。
4. 使用真实状态完成双客户端、访问隔离、画布、历史与下载的课程验收。
