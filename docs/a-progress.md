# A 第一周进度（2026-12-04）

`feat/a-week1` 已将 A 的正式 HTTP 服务接到 B 的 Worker 池、C 的磁盘镜像与 D 的恢复控制器和网页。集成使用 C 的 `fbe5639` 和 D 的 `a418f71`。

| 任务 | 交付 |
| --- | --- |
| 登录与权限 | 三个示例账号使用独立会话。图块预览和下载与详情、历史一样检查归属，管理员可查看全局状态。 |
| 作业提交 | 校验上传内容。原图及 manifest 持久化成功后由调度线程入队并返回作业 ID。满盘返回 507。 |
| 调度与提交 | 四个真实 Worker，默认严格 Priority，同级 FIFO，图块执行期间不抢占。D 校验 attempt 后调用 C 保存图块，再确认进度。 |
| Worker 故障 | 管理员终止请求进入调度线程，D 接收退出后重排并补充 Worker。同一图块最多三次 Worker 派发，存储失败时结束该作业的派发并保留已提交图块。 |
| 预览与下载 | 浏览器按需读取已提交图块的 PNG。最终图和结果标记写成功才启用下载。 |
| 正常重挂载 | 完成的作业可查询和下载。未完成作业保留已提交图块并显示 interrupted，自动续跑与历史跨进程恢复留在后续阶段。 |
| 策略实验 | Priority、FCFS、SJF 各运行三轮。见 [调度实验记录](a-scheduling-experiment.md)。Aging 策略已有单元验证，完整实验在第二周。 |

## 构建与启动

从仓库根目录，在 Ubuntu 24.04 或相应的 WSL2 中运行。

```bash
sudo apt install build-essential cmake libopencv-dev python3 pkg-config libcpp-httplib-dev nlohmann-json3-dev
cmake -S . -B build-ab -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-ab --parallel 1
ctest --test-dir build-ab --output-on-failure -j1
# 仅创建新镜像。已有镜像直接用于下一步启动。
build-ab/mkfs build-ab/demo.img 64 512
read -rs -p 'user1 password: ' PV_USER1_PASSWORD; echo
read -rs -p 'user2 password: ' PV_USER2_PASSWORD; echo
read -rs -p 'admin password: ' PV_ADMIN_PASSWORD; echo
export PV_USER1_PASSWORD PV_USER2_PASSWORD PV_ADMIN_PASSWORD
build-ab/src/server/pv_server "$PWD/build-ab/src/worker/pv_worker_process" build-ab/demo.img 8080
```

打开 `http://127.0.0.1:8080/`。演示 Worker 故障时可在启动前配置 `PV_WORKER_DELAY_MS=450`，便于在管理员界面观察忙碌进程。性能实验使用默认零延迟。

## 验证结果

WSL Ubuntu 24.04 的 Release 构建通过，CTest **9/9**。新增 HTTP 端到端测试使用真实磁盘镜像和 Worker，覆盖两个账号提交、跨账号访问隔离、管理员终止与自动补位、重派 attempt 历史、图块预览、最终 PNG 与串行参考字节一致、满盘拒绝或停止派发，以及正常重启后重新下载。修改的前端脚本通过 JavaScript 语法检查。

[接口交接说明](a-integration.md)

## 浏览器验收

通过 Microsoft Edge 验证了真实上传、处理期间禁用下载、已提交图块的画布像素、最终 PNG 下载、双账号隔离，以及管理员终止忙碌 Worker 后的恢复事件与进程补位。验收发现同一标签页换账号时旧详情仍显示，已修复退出时清理页面和忽略旧会话响应，复测通过。
