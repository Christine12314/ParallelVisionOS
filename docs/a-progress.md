# A 模块进度（2026-12-03）

分支为 `feat/a-week1`，基于 B 的 `feat/b-week1` 提交 `43aa79c`。当前可以复现 A 的调度实验和 A/B 交互。端到端作业服务进入 C/D 接口确认阶段，待接入真实存储和提交控制器后启用上传、状态查询、历史、下载和管理员操作。

| 方案安排 | 当前进度 |
| --- | --- |
| 12/1–2 登录与权限 | 实现三个预置账号的会话核心、作业归属判断、`POST /api/login` 和 Bearer 校验。HTTP 测试使用两个本机客户端。 |
| 12/3–4 队列与策略 | 默认严格 Priority、同级 FIFO、图块非抢占。另有 FCFS 和 SJF。SJF 用图块面积乘操作权重估算，3×3 模糊为 9，灰度与反色为 1。 |
| 12/5 A/B 联调 | 固定四 Worker，等待就绪后派发。测试覆盖四个忙碌 PID、高优先级插队、忙碌 Worker 退出、原优先级重新入队与新 attempt，重派结果和串行参考逐像素相等。测试回调模拟 C/D 的成功提交确认。 |
| 12/6 调度验收 | 调度对比程序可运行。全组课程验收仍需接通上传、持久化、可视化和下载。 |
| 12/7–9 Aging 与恢复 | 提前实现独立 Aging 策略与阈值测试。重启恢复队列、Aging 完整性能实验及动态池接入在后续集成阶段进行。 |

## 构建与验证

在 Ubuntu 24.04 或对应的 WSL2 发行版运行以下命令。

```bash
sudo apt install build-essential cmake libopencv-dev python3 pkg-config libcpp-httplib-dev nlohmann-json3-dev
cmake -S . -B build-a -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-a --parallel
ctest --test-dir build-a --output-on-failure
"$PWD/build-a/src/server/pv_schedule_benchmark" "$PWD/build-a/src/worker/pv_worker_process" > build-a/schedule.csv
```

本次在 WSL Ubuntu 24.04 使用 GCC 13.3 和 OpenCV 4.6 验证。4 项 CTest 测试通过，调度 CSV 共 36 条数据。HTTP 构建选项默认关闭，以便继续用 B 的原有依赖单独构建。启用后会编译 `pv_http_auth` 和登录测试。

调度实验固定图像尺寸、像素、操作、计划到达顺序和四个实际 Worker，关闭演示延迟。Priority、FCFS、SJF 各执行三轮。CSV 包含计划到达时间、作业从入队到首次派发的等待时间、从入队到最后一个图块确认的周转时间，以及该作业的最大图块等待时间。程序使用内存确认图块结果，正式实验仍需在完整系统上测量持久化及下载链路。

[C/D 接口确认和联调步骤](a-integration.md)
