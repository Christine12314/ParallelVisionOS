# 按 A/B 实际压缩包进行 C 存储联调

对照输入为 `ParallelVisionOS-feat-a-week1.zip` 和 `ParallelVisionOS-feat-b-week1.zip`。
两个包的同名 B 源码、头文件、测试、备份脚本逐文件 SHA-256 一致；仅公共根目录
`CMakeLists.txt`、`README.md` 不同。A 包已经包含 B，本次使用 A 包作为联合构建基线，
不叠加第二份 Worker 实现。解压副本放在被忽略的 `build/upstream/` 内，原始压缩包未修改。

## C 新增内容

- `include/parallelvision/storage.hpp`：`pv::storage::JobStorage`，直接接收 A/B 的类型。
- `src/fs/job_storage.cpp`：作业创建、manifest v1、图块记录、校验、最终 PNG 及完成标记。
- `src/fs/CMakeLists.txt`：独立的 `oslab_fs` 目标，可加入 A 的工程。
- `integration/CMakeLists.txt`：`pv_storage` 库及真实 A/B/C 联调测试。
- `tests/ab_storage_tests.cpp`：真实 DispatchLoop、Scheduler、四 Worker、存储与故障重派。
- `tests/test_real_backup.py`：直接调用 B 原始 `disk_backup.py` 验证 C 的真实磁盘。

底层磁盘格式仍为 C 的 v1；业务 manifest 与 tile 记录另有独立版本。
原始的 `FileSystem::mkdir/read/write_atomic/remove/list/sync/close` 接口继续有效。

## 在 C 当前工程复现

需 Linux/WSL、GCC、CMake、OpenCV 4、nlohmann-json、cpp-httplib 和 Python 3。
HTTP 依赖以 A 所用的 Ubuntu 24.04 版本为基线，适配层不修改 A/B 原始源码。

```bash
bash scripts/test_ab_integration.sh build/upstream/ParallelVisionOS-feat-a-week1
```

或手动构建：

```bash
cmake -S . -B build-ab -DCMAKE_BUILD_TYPE=Release \
  -DPV_AB_SOURCE_DIR="$PWD/build/upstream/ParallelVisionOS-feat-a-week1" \
  -DPV_BUILD_HTTP_AUTH=ON
cmake --build build-ab --parallel 2
ctest --test-dir build-ab --output-on-failure
```

如机器只安装 OpenCV core/imgproc/imgcodecs 开发组件，本项目提供最小查找模块；
装有官方完整 OpenCV CMake 配置时优先使用官方配置。

Ubuntu 26.04 系统 cpp-httplib 0.26 移除了 A 的 `Request::files`，无法直接编译原始 A。
本机为联合测试固定官方 v0.14.3 单头包（摘要记录在准备脚本），只影响本项目：

```bash
python3 scripts/prepare_httplib_compat.py
PV_HTTPLIB_COMPAT_ROOT="$PWD/build/deps/httplib-0.14.3" \
  bash scripts/test_ab_integration.sh build/upstream/ParallelVisionOS-feat-a-week1
```

Ubuntu 24.04 若已按 A 的步骤构建成功，可直接使用原系统依赖，无需此兼容包。

## 提交到全组 A 分支时的合并方式

保留 A 的根 `CMakeLists.txt`、README、server 和 worker 文件；不要整份覆盖它们。
加入 C 的 `include/common/`、`include/parallelvision/storage.hpp`、`src/fs/`、
`integration/`、新增测试、脚本及文档。在 A 根目录已有两个子目录之后加入：

```cmake
add_subdirectory(src/worker) # A 已有
add_subdirectory(src/server) # A 已有
add_subdirectory(src/fs)     # C 新增
add_subdirectory(integration) # C 新增；导出 pv_storage
```

正式服务端使用 `target_link_libraries(pv_server PRIVATE pv_storage)` 接入。
CMake 的存储工具和测试需要 C 的 `tests/fs_tests.cpp`，应一并提交。
独立 C 的根 CMake 只是本地验证入口，不是要覆盖 A 根配置的补丁。

## manifest v1

```json
{
  "schema_version": 1,
  "job_id": "1",
  "owner": "user1",
  "operation": "blur",
  "priority": "normal",
  "width": 513,
  "height": 257,
  "input_path": "/jobs/1/input.bin",
  "input_encoding": "original_encoded",
  "input_bytes": 12345,
  "input_sha256": "64位小写十六进制摘要，实际由代码计算",
  "tile_count": 6,
  "tiles": [
    {"tile_id": "1", "x": 0, "y": 0, "width": 256, "height": 256}
  ]
}
```

此为字段示意，真实 `tiles` 数量及摘要必须完整合法，由 `create_job()` 自动生成。
所有 ID 非零，内部为 `uint64_t`，JSON 为规范十进制字符串。
图块从 1 开始，按 B 的 `split_image()` 行优先顺序保存。
尺寸/坐标字段沿用 A/B 的 `width/height` 命名。

原始图片保留上传编码字节，使用 `input.bin`；`input_encoding` 明确其含义，
读取交给 B 的 `decode_image()` 按文件内容识别。这样不会把 JPEG 字节误称为 PNG，
也避免转码 PNG 增大后超过 B 的 64 MiB 输入限制。结果固定为真正的 `result.png`。

## tile v1：160 字节小端记录头 + 像素

| 偏移 | 内容 |
|---|---|
| 0—7 | `PVCTILE1` |
| 8 / 12 | u32 版本 1 / 头长度 160 |
| 16 / 24 / 32 | u64 job_id / tile_id / attempt_id |
| 40 / 44 / 48 / 52 | u32 x / y / width / height |
| 56 / 60 | u32 channels / Operation 编号（与 B 枚举一致） |
| 64 | u64 像素字节数 |
| 72—103 | 像素 SHA-256 原始 32 字节 |
| 104—135 | 整个头的 SHA-256；计算时本字段置零 |
| 136 | u32 来源 PID |
| 140—159 | 保留为零 |
| 160 起 | 无填充、逐行像素；gray 1 通道，invert/blur 为 BGR 3 通道 |

读取时同时校验身份、坐标、尺寸、通道、长度、头和像素摘要，防止同尺寸图块互换。
同一个有效文件的完全相同记录重复保存为幂等操作；不同记录覆盖返回 `already_exists`。
这是额外保护，仍不能代替 D 在写入前检查当前 assignment/PID/attempt。

## A 接入作业创建

在服务端调度线程持有 `JobStorage`。HTTP 线程将通过鉴权的上传命令投递到该线程，
归属取 `Identity`，不接受客户端指定 owner。

```cpp
pv::storage::JobStorage storage(fs);
auto m = storage.create_job(id, identity.username, upload.operation,
                            upload.priority, upload.encoded);
// 仅 create_job 返回成功后，才更新 owners/source 缓存并提交 A 调度器。
auto source = storage.read_source(id);
loop.scheduler().submit(id, m.priority, m.operation, m.width, m.height, pv::Clock::now());
```

以上为接入顺序示意，实际 Identity 的账号字段请用 A 的 `Identity::username`。
创建目录后依次写原图、manifest，manifest 最后发布；失败尝试清理该未入队目录。
如在后续 `Scheduler::submit` 前失败，调用方也要调用 `discard_unsubmitted()` 并回滚
owners/source 缓存。不要对已入队作业调用清理接口。存在同名作业时拒绝创建，不清理旧作业。

## D 接入提交与最终结果

```cpp
if (!loop.scheduler().begin_commit(result)) return; // 拒绝陈旧/重复/错误尺寸
storage.store_tile(result);                         // 成功才进入下一步
loop.scheduler().committed(result.attempt, pv::Clock::now());
// 最后一个图块提交后：
auto png = storage.finalize(result.attempt.job_id);
// finalize 成功才发布 result_ready=true 并开放下载。
```

`finalize()` 按 manifest 顺序读取所有有效图块，调用 B 的 `assemble_image/encode_png`，
保存 `result.png` 后再保存带长度/摘要的 `result.json`。后者是可下载完成标记。
`read_result()` 必须同时读到合法 PNG 与匹配标记才返回；最终保存失败不会删除已提交图块，
可以在问题解决后重新拼接，不必全部重新计算。

上例省略异常处理，不应直接把异常放任到服务主循环。错误处理约定：

| `failure_action(code)` | 调用方动作 |
|---|---|
| `fix_request` | 修复参数/格式/错误状态，不自动重新计算 |
| `wait_for_space` | 空间不足，暂停或报告失败；释放空间后再受控重试 |
| `stop_storage` | I/O、结构损坏、关闭/只读/挂载冲突，停止提交并检查存储 |

不应对所有错误立即 `retry()`，否则磁盘满会反复消耗 Worker。
Worker 退出的重派和补位仍由 D 负责；即使 B 的 assignment 已清空，写入失败也必须按
当前 `TileResult.attempt` 处理，不能只依赖之后的退出事件。

## B 的真实备份工具

`.pvb` 是 B 的容器格式，头长 48 字节，不能直接作为 C 镜像挂载，
也不能把整个 `.pvb` 文件的哈希与 `disk.img` 哈希直接比较。

停服、`sync/close` 后执行 B 原有命令：

```bash
python3 /path/to/A/scripts/disk_backup.py backup --offline disk.img disk.pvb
python3 /path/to/A/scripts/disk_backup.py restore --offline disk.pvb disk.img
```

恢复目标必须是已存在、同容量的普通文件。恢复后对 `disk.img` 运行 C 的 `check/inspect`，
重新挂载读取原图、manifest、每块及最终 PNG。工具内部验证容器的长度与 SHA-256，
C 验证目录/inode/位图及业务内容，两个层次都要通过。

## 本次联调边界

联调测试真实链接用户给的 A/B 源码，在测试程序内执行 D 应调用的提交/重派顺序。
没有修改 A 包的 `http_jobs.cpp/server_main.cpp`；其上传/下载占位返回仍然存在。
测试通过证明 C 能接收真实 Worker 结果并正确持久化，不代表正式 HTTP 上传到下载、
D 前端或生产恢复控制器已经接好。组内下一步按上述 API 替换 A 的存储占位并接入 D。
## 第二周异常重启交接

在启动调度前以读写方式打开镜像。C 在加载位图和 inode 之前自动恢复待处理的
undo 日志。之后对 `/jobs` 下的规范十进制作业目录调用
`JobStorage::inspect_recovery(job_id)`。

| 返回 | A 的处理 |
|---|---|
| `nullopt` | manifest 尚未发布，跳过此作业 |
| `committed` | 每项包含已校验的 job、tile、attempt ID，恢复完成状态 |
| `missing` | 仅包含确认不存在的图块，将这些图块交给 `resume_job()` 重派 |
| `result_ready=true` | 所有图块存在，且 PNG 与完成标记匹配，可以开放下载 |
| `result_ready=false` 且 `missing` 为空 | 用已提交图块重新拼接并发布，不重派图块 |
| `FsError` | 报告恢复异常。遇到校验失败或 I/O 错误时保留证据，不归类为缺失 |

已发布的 manifest 必须能通过版本、身份、坐标和原图摘要校验。图块记录必须通过
身份、坐标、通道、长度和摘要校验。最终 PNG 必须有匹配的 `result.json` 完成标记。
已提交图块的 attempt 从其记录返回。尚未提交尝试的最大编号、历史和跨重启隔离
由 A/D 的执行状态契约提供。

恢复期间由单一服务实例独占镜像。备份或更换镜像前先完成恢复，再同步并关闭。
具体日志协议及镜像管理限制见 [磁盘格式](storage-format.md)。
