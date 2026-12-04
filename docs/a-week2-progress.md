# A 第二周进度与交接（2026-12-05）

## 已完成：Aging 可选调度模式

正式服务新增 `PV_SCHEDULE_POLICY=aging`。默认仍为严格 Priority 基础验收模式；其他可选值为 `fcfs`、`sjf`。Aging 阈值由 `PV_AGING_AFTER_MS` 指定，默认 2000 ms，可设置 1–300000 ms。服务启动时读取配置，不修改 HTTP、Worker IPC 或存储接口。

验证使用 Ubuntu 24.04 WSL2 的 Release 构建、真实 HTTP 服务和四个真实 Worker。先使普通作业占满四个 Worker，并留下普通图块在就绪队列；等待超过 100 ms 后提交高优先级作业。管理员状态接口显示较早入队的普通图块排在新高优先级图块前，两份作业最终均完成。普通/高优先级基础行为及同级 FIFO 由既有调度测试覆盖。全套 CTest 为 **9/9**。复现命令：

```bash
cmake --build build-ab --parallel 1
ctest --test-dir build-ab --output-on-failure -j1
ctest --test-dir build-ab -R '^week1_http_e2e$' -V
```

本次验证确认提升顺序和服务可运行；它不构成高优先级持续到达条件下的等待时间统计。完整 Priority/Aging 对比和量化实验仍待执行。

## 下一步接口边界

A 的恢复队列需要在服务重启时从 C 的持久状态判定每个图块是已有效提交、未提交还是提交中断，并只重派缺失图块。D 的 Attempt ID 与历史需要明确跨进程重启后的恢复规则，避免旧 Worker 结果被接受或历史重复。C 的任意崩溃点一致性与 D 的服务端异常续跑属于第二周联合验收；在这些契约和测试完成前，当前正式服务仍把未完成作业显示为 `interrupted`，不宣称自动续跑已完成。

后续 A 项目还包括恢复 API、完整调度实验、主分支集成和压力测试。
