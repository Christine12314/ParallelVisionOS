# D 第二周：服务端故障注入与重启恢复实验

## 实验目的

检查正式服务进程在 Worker 正在执行时突然退出后，启动扫描是否能够利用 C 的磁盘提交记录和 D 的
RecoveryStore 历史继续作业。重点观察已提交图块是否保留、缺失图块是否从旧 Attempt ID 的下一序号重派，
以及最终下载结果是否与串行参考 PNG 完全一致。

本实验不实现新的恢复流程。A 的正式服务已经接入 RecoveryStore 和启动恢复；脚本通过正常 HTTP 上传、
管理员状态/用户历史接口和真实服务器重启来验证该集成。

## 环境和方法

实验运行在本项目 Linux 构建环境中，使用正式 `pv_server`、真实 `pv_worker_process`、C `mkfs` 建立的
文件系统镜像，以及 `pv_worker_demo --serial` 生成参考 PNG。输入图片尺寸固定为 1025×769、操作为 blur；
脚本使用指定随机种子生成 PPM 输入。每个重复试验和故障场景使用独立临时镜像。

有两个故障场景：

1. **Worker 执行中崩溃**：等到作业存在 running 图块且尚无 committed 图块，再对服务进程发送 SIGKILL。
2. **部分提交后崩溃**：等到至少一个图块 committed，同时还有图块 running，再对服务进程发送 SIGKILL。

进程被杀后，使用同一镜像重新启动正式服务，重新登录并轮询作业完成。脚本读取每个 tile 的持久化执行历史，
确认崩溃前已 committed 的图块仍只有原 Attempt，不被重跑；崩溃时 running 的图块先记录
`interrupted_by_restart`，随后使用递增的 Attempt ID 完成。然后下载结果，与相同输入的串行 PNG 做逐字节比较。
Scheduler 对 stale Attempt 的 `begin_commit()` 拒绝另由 `d_restart_recovery` 测试覆盖；本 HTTP 实验通过持久化
历史确认旧 Attempt 没有成为最终提交，且新 Attempt 成功提交。

故障阶段由同一次 `/api/admin/state` 快照确认，并在该快照后立即发送 SIGKILL。`committed_before_crash`
记录该快照中的已提交数。极短的查询返回至信号送达间隔内，如果某个观察为 running 的 Worker 已把 tile
提交到 C，启动时 C 的 `committed` 事实会使它得到 `committed_recovered`；这类边界情况单列为
`late_committed_tiles`，不会错误计入重派。重派图块数只统计崩溃快照中 running、重启后确实从旧 Attempt
前进到下一 Attempt 的图块。

恢复耗时定义为服务 SIGKILL 发出至重启服务发布 `result_ready` 的墙钟时间，包含启动恢复、图块重派和结果发布。

## 复现步骤

在仓库根目录构建：

```bash
cmake -S . -B build-d-week2-final -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-d-week2-final --parallel
```

运行两个场景各两次，固定种子为 20261210，输出写入证据 CSV：

```bash
python3 scripts/d_server_fault_injection.py \
  --server build-d-week2-final/src/server/pv_server \
  --worker build-d-week2-final/src/worker/pv_worker_process \
  --demo build-d-week2-final/src/worker/pv_worker_demo \
  --mkfs build-d-week2-final/mkfs \
  --seed 20261210 --repeats 2 --worker-delay-ms 1100 \
  --scenarios worker_executing partial_commit \
  --output-csv docs/evidence/d-week2/recovery.csv
```

脚本也注册为 CTest `d_server_fault_injection`，以两个场景各一次做自动回归。该测试将 CSV 写入 build 目录，
不会覆盖仓库中的实验记录。

## 实测结果

以下结果由本工作环境实际运行脚本两轮所得，原始数据见
[`evidence/d-week2/recovery.csv`](evidence/d-week2/recovery.csv)。CSV 同时记录 late committed 边界数和结果摘要。

| 场景 | 崩溃前已提交（两轮） | 重派图块数（两轮） | 恢复耗时（秒，两轮） | Attempt 递增 / 最终 PNG |
|---|---:|---:|---:|---|
| Worker 执行中崩溃 | 0 / 0 | 4 / 4 | 7.226 / 7.263 | 两轮均通过 / 两轮逐字节一致 |
| 部分提交后崩溃 | 1 / 1 | 4 / 4 | 7.305 / 7.108 | 两轮均通过 / 两轮逐字节一致 |

四轮实验均未观察到阶段快照与 SIGKILL 之间额外完成提交的边界图块（`late_committed_tiles=0`）。
最终 PNG 的 SHA-256
按输入种子分别相同：seed 20261210 为
`8ef2a0bae598c2630ab12e093f88c5f92a6e943bb5f6cb30604f37a384c3aee4`；
seed 20261211 为
`ac491a24ba4edfd2c40d252f4353476898c455c7d97320dfafd9d933199293a0`。

## 结论与限制

脚本的成功条件是：两个指定阶段均能观察到后杀服；服务用原磁盘重新启动并完成作业；崩溃前的 committed
图块不新增 Attempt；running 图块的 Attempt 递增且旧记录被标记中断；最终 PNG 与串行参考字节完全相同。
若任一阶段超时、历史不符或图像不同，脚本非零退出，不写入完整的成功记录。

该实验验证本机磁盘镜像、当前服务配置和固定测试负载，不代表掉电硬件故障、真实文件系统介质损坏或长时间生产负载。
`d_restart_recovery` 负责直接检查 Scheduler 拒绝旧 Attempt；HTTP 实验不伪造内部 Worker IPC 结果。
