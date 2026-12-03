# A 服务端与调度对接说明

## 已验证的 A/B 调用

A 的 CMake 目标 `pv_scheduler` 链接 `pv_worker`。由同一个事件循环构造和使用 [DispatchLoop](../include/parallelvision/dispatch_loop.hpp)，传入 `pv_worker_process` 的路径。启动最多等待 5 秒，四个进程均就绪才接受派发。每轮 `step()` 对 B 调用 `poll_once()`，按结果、退出、派发的顺序处理。图块编号以 `split_image()` 的顺序从 1 开始。派发成功后才从队列移除图块并记下 PID、派发时间与 attempt。

[Scheduler](../include/parallelvision/scheduler.hpp) 维护作业、图块、就绪队列和尝试历史。基础 Priority 模式按高、普通两队列取任务。同级按入队顺序执行。重试进入原优先级的队尾，下次成功派发时记录新的 attempt。FCFS 按全局入队顺序取任务。SJF 估算成本相同则按入队顺序。Aging 只在选中该策略时生效，普通图块达到阈值后与高优先级图块按入队顺序竞争。

## C 和 A 需要确认

- 确认文件系统适配层的 `mkdir/read/write_atomic/list` 签名、同步语义和错误码，尤其是磁盘满时能否区分可重试错误。
- 确认 manifest 字段及版本。A 建议记录十进制作业 ID、归属账号、操作、优先级、原图路径和尺寸、从 1 开始的图块编号及坐标。约定一次提交失败后如何清理未完成作业目录，保证只有原图和 manifest 均成功保存才调用 `Scheduler::submit()`。
- 确认 C/D 的图块记录格式和最终 PNG 写入责任。所有图块有效提交后，按 manifest 顺序读取图块、拼接并原子写入 `result.png`。该写入成功才开放下载。A/B 的原图获取回调返回当前派发所需的解码图像，实际读取与缓存策略在接入 C 时确定。

## D 和 A 需要确认

- 结果回调收到 `TileResult` 后，调用 `begin_commit(result)` 检查状态、PID、attempt 和尺寸。返回 true 后可写入 C。持久化成功才调用 `committed(id, now)`，失败则通过 `retry(id, pid, now, reason)` 重排。过期、重复或已提交 attempt 的状态变更会被拒绝。
- 退出回调收到 `WorkerExit`，检查原 assignment 后调用 `retry`。由恢复控制器负责按池目标补足 Worker，并确认补进程失败时的退避和图块重试预算。管理员终止接口先确认角色，再由事件循环调用 `terminate_worker(pid)`，后续退出事件负责决定是否重排。
- 确认前端需要的作业详情、图块历史、预览和管理员快照字段。建议 JSON 中的作业、图块与 attempt ID 用十进制字符串，PID 用整数。HTTP 线程使用只读快照，并向事件循环投递上传和终止等变更请求。D 和 A 需要确认由谁生成事件序号、时间戳，以及等待和重试的前端状态字段。
- 第二周确认重启扫描传给 A 的作业、已提交图块和 attempt 代次信息。A 据此建立缺失图块队列，避免有效图块重复执行。

## 登录接口

构建时启用 `PV_BUILD_HTTP_AUTH` 后，`pv_http_auth` 提供 `register_login()` 和 `authenticate_request()`。部署方构造 `Sessions` 时提供 `user1`、`user2`、`admin` 的本地配置密码。两个普通用户的作业访问通过 `Identity::can_access(owner)` 判断。管理员专用路由另检查角色。

`POST /api/login` 接收 JSON 字段 `username`、`password`，成功返回 `token`、`username`、`role`。受保护请求使用 `Authorization: Bearer <token>`。作业及管理员路由已注册到 pv_server。上传和下载的存储动作待接入 C/D。

## 联调顺序

1. C 用测试镜像接通原图和 manifest 写入。并行提交两个不同账号的作业，核对归属字段、作业可见性和写入失败响应。
2. D 接通图块校验、原子写入和提交确认。关闭一个本项目登记的忙碌 Worker，检查原 attempt、重新入队、新 attempt 和替换进程。将最终 PNG 与串行参考对比。
3. 接上状态、历史、预览和下载，检查完成数只在提交成功后增加。用两个普通账号和管理员会话完成全流程验收。
4. 接入服务端重启扫描，验证仅派发缺失图块，再运行完整系统调度实验。

[进度、构建和实验命令](a-progress.md)

## A 已实现的路由

| 路由 | 当前行为 |
| --- | --- |
| GET /api/jobs | 返回本人作业摘要，管理员可查看全部。 |
| GET /api/jobs/:id | 按归属返回详情、图块坐标、状态与完成数。 |
| GET /api/jobs/:id/tiles/:tid/history | 按归属返回 attempt、PID、入队/派发/结束的进程相对毫秒时间及 outcome。 |
| POST /api/jobs | multipart 接收 image、operation、priority。operation 为 gray/invert/blur，priority 为 normal/high。校验及解码通过后当前返回 503 job_storage_unavailable。 |
| GET /api/jobs/:id/download | 校验归属，当前返回 503 result_storage_unavailable。 |
| GET /api/admin/state | 仅管理员，返回 jobs、queue、workers。 |
| POST /api/admin/workers/:pid/terminate | 仅管理员。调度线程调用 B，接受终止返回 202，空闲或不存在返回 409，调度不可用返回 503。 |

作业、图块和 attempt ID 用十进制字符串。未登录返回 401，普通用户访问管理员接口返回 403，不存在或归属他人的作业统一返回 404。调度线程生成不可变快照，HTTP 线程读取快照。接入 C/D 后，在每批状态变更完成时刷新快照。最终 PNG 保存成功后才能开放下载。
