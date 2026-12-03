# D 模块第一周交付

## 独立完成

- `RecoveryController` 适配 A 的 `DispatchLoop`、`Scheduler` 和 B 的 `TileResult`、`WorkerExit`：
  提交前按当前 attempt/PID/尺寸校验，存储成功后确认提交，存储失败或 Worker 带任务退出时重排。
- 进程异常退出后按 B 暴露的 `target_count()` 和 `spawn_worker()` 恢复 Worker 容量；主动缩容退出不补进程。
- 进度及恢复事件记录来自 A 的作业状态。真实 Worker 测试覆盖退出重派、Attempt ID 递增、存储失败重试、
  重复提交、陈旧结果拒绝，以及提交前已完成图块不因其他 Worker 故障而重做。
- 真实竞态测试在 Worker 产出结果后、事件循环读取前终止该 Worker，检查 B 同一轮报告的结果先于退出交付；
  已提交结果不再重排，退出后 Worker 容量恢复。
- Canvas 可消费图块对象中的 `pixels` 字节数组或 Base64 字符串及 `channels`（1=灰度、3=BGR、4=BGRA），
  且只把 `committed` 图块的像素绘制为结果；缺少像素时继续以颜色显示调度状态。

## 待联调 / ABC 缺失项

- A 当前 `GET /api/jobs/:id` 详情只提供 `tile_id`、坐标、尺寸和状态，未提供已提交图块的 `pixels`
  或 `channels`，也没有独立图块像素读取路由。因此画布接收及绘制能力已实现，但真实 HTTP 像素预览
  需 A/C 确认并提供受作业归属校验的图块像素接口/载荷。
- A 当前上传和下载路由分别返回 `job_storage_unavailable`、`result_storage_unavailable`；
  D 没有 C 的文件系统接口或原子提交 API，不能独立完成持久化提交及重启恢复联调。
- RecoveryController 的 `Committer` 是 D 提供的适配回调，不是 C 的存储实现。上线前需由集成方将其接到
  C 的原子图块写入，并确认错误码、落盘后的提交时序和作业重启恢复协议。
- 实际服务端 HTTP 处理由单事件循环拥有；并行结果与退出按 B 的现有顺序在该循环内串行处理。
  第一周交付验证单循环的事件顺序，不代表跨线程 Scheduler 调用安全。

## 测试命令

从仓库根目录执行：

```bash
cmake -S . -B build-a -DCMAKE_BUILD_TYPE=Release -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-a --parallel
ctest --test-dir build-a --output-on-failure
```

本次验证：全套 CTest 5/5 通过；浏览器 Canvas 用单像素 BGR 输入验证转换并绘制为红色 RGBA 像素。
