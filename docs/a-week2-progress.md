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

后续 A 项目还包括恢复 API、零延迟性能实验、主分支集成和压力测试。
