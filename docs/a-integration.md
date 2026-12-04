# A 第一周集成接口

正式服务端以 A 的单一调度事件循环为中心。A 管理会话、作业归属、派发和 HTTP 状态，B 提供四进程池与图像处理，C 提供 `JobStorage` 和镜像持久化，D 提供 `RecoveryController` 和网页。启动方法见 [A 第一周进度](a-progress.md)。

基础验收默认使用严格 Priority。可在启动前设置 `PV_SCHEDULE_POLICY=fcfs` 或 `PV_SCHEDULE_POLICY=sjf` 运行扩展策略；该选项在服务启动时读取，不需要变更组员接口或 HTTP 请求。正式服务的并发上传、两种 Worker 终止路径和扩展策略验证见 [补充验收](a-progress.md#第一周补充验收)。

## 作业状态与存储

1. HTTP 验证身份、图像和参数，将上传命令交给调度线程。账号归属来自服务端会话。
2. 调度线程调用 C 的 `create_job()`，使原图和 manifest 持久化，再把作业加入 A 的就绪队列。C 的 [manifest v1 和图块格式](ab-integration.md) 继续沿用。
3. 调度线程把 B 的结果和退出事件依次交给 D。D 验证 PID、attempt 和尺寸，调用 C 的 `store_tile()`，然后通知 A 增加完成数。
4. 最后一块确认后，A 调用 `finalize()`。最终 PNG 和结果标记均落盘，才发布 `result_ready: true`。之后下载通过 C 的 `read_result()` 校验并读取结果。

存储提交失败后，A 结束受影响作业的派发，保留已提交图块和存储错误码。Worker 退出按原优先级重排，同一图块最多派发三次。管理员终止仅接受 B 池中登记的忙碌 Worker。正常重启读取目录和 manifest，恢复已完成作业的查询和下载。中断作业的已提交图块可预览，自动续跑以及历史跨进程恢复属于后续任务。

## HTTP 路由

| 路由 | 请求与成功响应 |
| --- | --- |
| POST /api/login | JSON username、password。200 返回 token、username、role。 |
| POST /api/jobs | multipart image、operation、priority。operation 为 gray、invert 或 blur。priority 为 normal 或 high。201 返回 job_id。 |
| GET /api/jobs | 200 返回可访问的作业摘要。 |
| GET /api/jobs/:id | 200 返回图块坐标、状态、完成数、error、result_ready。 |
| GET /api/jobs/:id/tiles/:tid/history | 200 返回 attempts，含 PID、attempt ID、进程相对时间和 outcome。 |
| GET /api/jobs/:id/tiles/:tid/pixels | 200 返回已提交图块的 image/png。未提交返回 409。 |
| GET /api/jobs/:id/download | 200 返回最终 image/png。结果未就绪返回 409。 |
| GET /api/admin/state | 200 返回 jobs、queue、workers、最近的 events。 |
| POST /api/admin/workers/:pid/terminate | 202 表示进程池接受终止。空闲或不存在的 PID 返回 409。 |

受保护路由使用 Bearer 会话。未登录返回 401，普通用户访问管理员接口返回 403，访问不存在或不属于自己的作业返回 404。上传空间不足返回 507，作业详情中的 `error` 会报告处理期间的失败。作业、图块与 attempt ID 均使用十进制字符串。HTTP 查询读不可变快照，存储操作和 Worker 控制命令在调度线程执行。

D 页面与 API 由同一个本机服务提供。画布按需读取已提交图块的 PNG，下载按钮读取 `result_ready`。管理员页面显示 Worker 状态、执行历史和恢复事件。
