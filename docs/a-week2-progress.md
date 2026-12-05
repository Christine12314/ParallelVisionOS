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

## 下一步接口边界

A 的恢复队列需要在服务重启时从 C 的持久状态判定每个图块是已有效提交、未提交还是提交中断，并只重派缺失图块。D 的 Attempt ID 与历史需要明确跨进程重启后的恢复规则，避免旧 Worker 结果被接受或历史重复。C 的任意崩溃点一致性与 D 的服务端异常续跑属于第二周联合验收；在这些契约和测试完成前，当前正式服务仍把未完成作业显示为 `interrupted`，不宣称自动续跑已完成。

## 已完成：恢复队列的调度层入口

新增 `Scheduler::resume_job()`，输入必须是恢复适配层确认过的 manifest 图块矩形、每块的有效提交标志和最后 attempt 编号。入口保留有效提交图块，只将缺失图块加入原优先级队列，并从持久化 attempt 编号继续派发。单元测试检查部分提交保留、高优先级恢复作业入队顺序、Attempt ID 递增和旧 attempt 拒绝。

这个接口是 A 内部调度层的独立工作，**尚未接入启动扫描或 HTTP 恢复 API**。当前 C 的 `JobStorage` 不提供 attempt 元数据；D 也尚未确认跨服务重启的 Attempt ID 与历史规则。A 不能据此从现有持久化数据安全地判定最后 attempt 或半提交结果。接入恢复闭环前必须完成 C/D 对接；未完成作业目前仍按 `interrupted` 处理。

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

## 待 C/D 对接与剩余工作

恢复接口对接需要 C 明确恢复扫描时各图块有效提交的原子判据、半写入处理和最后 attempt 元数据读写；D 明确 Attempt ID 跨重启延续策略、历史格式、旧结果拒绝规则及恢复事件/API 的 UI 消费字段。接到双方接口后，A 才能在启动扫描中调用 `resume_job()`，实现恢复 API 并参与服务端崩溃续跑联调。

A 后续仍有与 C/D 联合完成的恢复闭环、主分支集成、目标环境压力回归；当前已独立完成的 A 第二周代码与实验见本记录。
