# A 第一周进度（2026-12-03 更新）

分支为 `feat/a-week1`，基于 B 的 `feat/b-week1` 提交 `43aa79c`。本轮补齐了可独立开发的 HTTP 入口、请求校验、权限隔离、真实调度快照、管理员终止命令投递及调度实验记录。当前停在 C 的持久化适配和 D 的提交/恢复控制器接入处。

## 已完成并验证

| 第一周任务 | 实现与验证 |
| --- | --- |
| 服务端启动与配置 | 新增 `pv_server`，校验端口与三个密码配置，限制请求体和读写超时。默认监听 127.0.0.1。启动四个真实 Worker 并等待就绪，SIGINT/SIGTERM 关闭 HTTP 并清理子进程。 |
| 登录与权限 | 三个预置账号、Bearer 会话。普通用户只能列出和读取自己的作业、历史和下载入口；跨用户访问返回 404，管理员接口对普通用户返回 403。 |
| HTTP 请求处理 | 上传采用 multipart，严格验证 image/operation/priority 字段、图片大小、编码及像素限制。ID/PID 越界或非法输入返回明确错误。 |
| 查询与快照 | 实现作业列表、详情、图块尝试历史和管理员状态路由。JSON 从 A 调度器及真实 Worker 状态生成；HTTP 线程读取不可变快照，不访问或改动调度器。 |
| 管理员终止 | 鉴权后向单一事件循环投递命令；事件循环调用 B。仅忙碌 Worker 可终止，返回 202；空闲或不存在返回 409。队列满、关闭或异常返回 503。 |
| 调度 | 严格 Priority、同级 FIFO、图块非抢占；FCFS、SJF 和独立 Aging。A/B 测试验证四个忙碌 PID、优先级派发、退出后原优先级重排、新 attempt、最终像素与串行参考一致。 |
| 实验与交接 | 三策略各运行三轮、共 36 行数据，包含实际到达时间、首次等待、周转与最大图块等待。原始 CSV 和汇总随仓库交付。 |

## 仍需 C/D 接入的内容

- 原图与 manifest 成功持久化后创建作业并入队；作业归属由登录会话决定。当前合法上传返回 `503 job_storage_unavailable`，不创建临时内存作业。
- D 校验结果后调用 C 原子提交，成功再更新 A 的完成数，失败执行恢复路径。真实结果提交、持久化事件和最终 PNG 生成尚未在 HTTP 服务里接入。
- 下载完成的 PNG、图块预览和前端最终字段需联调。当前授权后的下载入口返回 `503 result_storage_unavailable`；实际服务尚无持久化作业，列表为空。
- Worker 异常后的生产恢复、补进程及失败重试预算由 D 接入。当前测试覆盖 A/B 的重派能力，独立 HTTP 服务只记录退出并刷新真实 PID 快照。
- 完整双用户上传到下载的第一周验收仍需真实 C/D 模块。第二周的重启恢复、动态进程池集成和 Aging 完整实验另行推进。

## 构建与启动

在 Ubuntu 24.04 或对应 WSL2 中：

```bash
sudo apt install build-essential cmake libopencv-dev python3 pkg-config libcpp-httplib-dev nlohmann-json3-dev
cmake -S . -B build-a -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-a --parallel
ctest --test-dir build-a --output-on-failure
read -rs -p 'user1 password: ' PV_USER1_PASSWORD; echo
read -rs -p 'user2 password: ' PV_USER2_PASSWORD; echo
read -rs -p 'admin password: ' PV_ADMIN_PASSWORD; echo
export PV_USER1_PASSWORD PV_USER2_PASSWORD PV_ADMIN_PASSWORD
build-a/src/server/pv_server "$PWD/build-a/src/worker/pv_worker_process" 8080
```

HTTP 构建选项默认关闭，兼容 B 原有依赖。启用后产生 `pv_server`、`pv_http_auth` 和 HTTP 测试。服务仅提供 API，D 的 Web 页面未接入。账号配置在 Worker 创建前从服务进程环境移除。密码配置和令牌不写入仓库。

## 本轮验证结果

WSL Ubuntu 24.04、GCC 13.3、OpenCV 4.6、Release：4 项 CTest 全部通过。HTTP 用例覆盖跨用户列表/详情/历史/下载隔离、管理员鉴权、非法 PID、不忙碌进程、非法图像和合法上传的明确未接入响应。另实际启动 `pv_server`，验证登录、四个不同真实 PID、空闲终止被拒绝、SIGTERM 正常退出。

HTTP 权限测试用两个归属不同的调度器作业作为测试夹具；实际服务不会伪造作业。三轮实验均关闭演示延迟，使用四个 Worker，详见 [调度实验记录](a-scheduling-experiment.md)。

[接口交接及路由规范](a-integration.md)
