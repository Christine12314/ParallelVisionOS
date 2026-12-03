# A/B/D 接入约定

本文说明底层文件接口。依据本次 A/B 实际压缩包新增的业务适配层、manifest 和图块
格式，以及联合构建方式，以 [实际源码联调说明](ab-integration.md) 为准。

## 构建和生命周期

将本仓库作为子目录时，可直接链接 `oslab_fs`：

```cmake
target_link_libraries(your_server PRIVATE oslab_fs)
```

服务端启动后创建一个长期持有的对象；HTTP 线程、提交逻辑共享它。
所有公共调用由同一把 fs mutex 保护。Worker 不直接打开镜像。

```cpp
#include "common/filesystem.hpp"
using namespace oslab::fs;

// format 由部署/初始化工具执行一次，不应在每次启动时调用。
FileSystem storage("disk.img", MountOptions{64, false});
storage.mkdir("/jobs"); // 仅初始化时；重复创建返回 already_exists
storage.mkdir("/jobs/123");
storage.mkdir("/jobs/123/tiles");
storage.write_atomic("/jobs/123/input.png", png_bytes);
storage.write_atomic("/jobs/123/manifest.json", manifest_bytes);
```

示例中的 `png_bytes`、`manifest_bytes` 都是调用方提供的 `Bytes`，
本模块不解析图像或作业 JSON。图块文件格式、校验和及作业字段由全组公共协议确定；
磁盘目录和块格式见 `storage-format.md`。

## API

| 调用 | 返回/错误约定 |
|---|---|
| `format(image, options)` | 新建镜像；已有文件返回 `already_exists`，绝不自动覆盖 |
| `mkdir(path)` | 创建单级目录；要求父目录已存在 |
| `read(path)` | 返回完整 `Bytes`；不接受目录 |
| `write_atomic(path, bytes)` | 整文件创建或替换；不接受目录，不自动建父目录 |
| `remove(path)` | 删除文件或空目录，拒绝删除根目录 |
| `list(path)` | 返回名称、inode、类型和长度 |
| `sync()` | 同步镜像；直写缓存没有待刷脏块 |
| `close()` | 同步并释放独占锁，可重复调用；之后数据操作返回 `closed` |
| `stats()` | 总容量、可用块、可用 inode、索引逻辑上限及缓存统计 |
| `check()` | 只读一致性报告；不修改或修复磁盘 |
| `inspect_image(image)` | 离线检查完整结构并返回长度、版本和全镜像 SHA-256 |

错误通过 `FsError` 抛出，`code()` 返回稳定枚举，`what()` 是可读说明。
调用方应按错误码处理，不要解析字符串。主要错误码如下：

- 参数/路径：`invalid_argument`、`not_found`、`already_exists`、`not_directory`、
  `is_directory`、`directory_not_empty`。
- 资源：`no_space` 同时涵盖数据块、inode 或临时提交空间不足；
  `file_too_large` 表示超出逻辑索引上限。
- 存储/生命周期：`io_error`、`corrupt`、`busy`、`closed`、`read_only`。

## A：作业创建

先建立作业目录和 tiles 子目录，持久化原图及 manifest，两个写入都成功后才入队。
两个文件之间不具备多文件事务；如果创建过程中失败，调用方要清理未入队目录，
或记录创建失败。一个对象的 mutex 不替代 A 的作业状态管理锁和权限校验。

## B：原图读取、结果拼接和备份

读取原图的请求由服务端执行 `read()`，再将图块数据通过 IPC 送给 Worker。
最终拼接 PNG 通过 `write_atomic()` 保存，成功后才标记作业完成。
可在内存复用原图，避免每个图块都重复读/解码整张图片。

离线备份流程：

1. 停止接收请求，等待正在执行的存储调用结束。
2. 服务端显式 `sync()`、`close()`，再退出，确保没有其他存储使用者。
3. C 调用 `inspect_image()` 检查原镜像，记录镜像长度和摘要。
4. 调用 B 的 `disk_backup.py backup --offline` 生成 `.pvb` 容器；B 工具校验负载长度和摘要。
5. 恢复时同样停服、关闭镜像，调用 B 的 `restore --offline`；目标须是已存在、同容量的镜像文件。
6. 对恢复后的 `disk.img` 检查结构及原始镜像摘要，再核对作业目录、图块和最终图像字节内容。

`.pvb` 包含额外容器头，不能直接传给 `inspect_image()` 或作为磁盘挂载，
也不能将整个容器文件的哈希与原始镜像哈希直接比较。

`sync()` 本身不阻止后续写入，不能把“调用一次 sync 后在线复制”当作一致备份。
`inspect_image()` 持有独占锁进行检查及哈希，但返回后锁即释放；
B 的工具仍须保证整个复制/恢复窗口持续停服。

## D：图块提交

```cpp
try {
    // job_id/tile_id/attempt_id、尺寸和完整性先由 D 校验。
    storage.write_atomic("/jobs/123/tiles/1.bin", complete_tile_bytes);
    // 只有返回成功后，才通过 A 更新 COMMITTED、完成数及真实画布。
} catch (const FsError& e) {
    // 保存错误；按业务规则重试或报告失败，不能计入完成数。
}
```

此处只是调用顺序示例。存储不会识别陈旧 attempt 或拒绝合法的重复路径覆盖，
这些检查由 D 和 A 的单一调度事件循环完成。文件提交成功后到状态发布前的
竞态仍由上层串行状态机处理。`events.log` 暂无 append 接口，可在内存维护内容，
再整文件替换；事件很多时应控制写入频率，不能给每个事件都复制无限增长的日志。

## 第一周提交清单

提交源码、公共头文件、CMake、脚本、测试、格式说明和接入说明。
不要提交 `disk.img`、备份镜像、`build/`、编译产物或实际用户图片。
运行构建脚本后应通过全部测试，再在全组统一 Linux 环境完成一次联调。
单模块测试不能代替 A/B/D 接入后的完整作业验收。
