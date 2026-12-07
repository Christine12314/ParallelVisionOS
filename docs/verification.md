# 第一周验证记录

验证日期：2026 年 12 月 3 日。以下为本仓库实际运行结果。

## 环境与命令

| 环境 | 编译器 | 结果 |
|---|---|---|
| 本机 Windows，MSYS2 UCRT64 原生编译 | GCC 16.1.0，C++17，Release `-O2 -DNDEBUG` | 12/12 组通过 |
| 本机 Ubuntu 26.04.1 LTS，WSL2 | GCC 15.2.0，C++17，Release `-O2 -DNDEBUG` | 12/12 组通过 |

```bash
bash scripts/build_and_test.sh
```

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File scripts/build_and_test.ps1 -Configuration Release
```

首次 Linux 验证使用 GCC 回退路径；本轮已安装 CMake 并通过 A/B/C 的联合构建及
7 项 CTest。具体源码基线、依赖版本与结果见下文。方案建议的 Ubuntu 24.04
及 A/B/D 所在统一环境仍需组内复现。

## 自动化测试

1. 格式化、几何验证、拒绝覆盖已有镜像、拒绝重复挂载。
2. 多级目录、路径错误、名称上限、UTF-8 名称、二进制/空文件和空间回收。
3. 直接索引、一级间接索引、二级间接索引的边界读写及回收。
4. 保存完整作业目录、显式同步关闭、正常重启读回、只读模式。
5. 数据区完全满、替换失败保留旧内容、发布父目录前空间不足、删除后复用。
6. inode 耗尽、失败不泄漏、释放及复用 inode。
7. 8 个线程写入 96 个不同文件；4 个线程覆盖同一文件，读者只能看到完整版本；
   大目录跨直接/间接索引边界缩小及删除。
8. 确定访问序列下核对 LRU 命中/淘汰次数，验证直写及已回收块的缓存一致性。
9. 离线整盘复制、修改、恢复；比较完整镜像 SHA-256，并读回图块及结果。
10. 损坏头、截断镜像、无归属块、超出逻辑上限的 inode 长度检测。
11. SHA-256 空串、`abc`、100 万个 `a` 的已知测试向量。
12. 对数据写入、位图更新、inode 发布和同步逐点注入单次失败，检查回滚、空间计数、
    旧内容及正常重启后的结构；另验证删除目录块的运行时回滚。

这些测试未模拟任意时刻掉电，也不证明第二周要求的崩溃一致性。
上述底层 12 组测试中的 PNG 路径存放确定性二进制负载，验证存储字节正确性。
本轮新增的业务联调另使用真实 PNG、真实 Worker 及 B 的串行像素参考，见下文。

## 命令行及格式互通

- Windows 下使用中文镜像绝对路径、中文文件系统路径、中文宿主机输出文件名，
  完成 `mkfs → mkdir → put → get → check → inspect`。
- 导入、导出内容通过系统 `Get-FileHash` 比较一致；工具的全镜像 SHA-256
  与系统 `Get-FileHash -Algorithm SHA256` 一致。
- Linux 下使用默认 512 MiB、4096 个 inode 的镜像完成同一流程；
  镜像 SHA-256 与系统 `sha256sum` 一致。
- Linux 能检查并读出 Windows 生成的中文路径镜像及其文件，导出内容一致。

## LRU 实验

`fsctl IMAGE cache-bench 3` 创建 24 个各 4096 字节的数据文件。
每轮重复访问 8 文件热集，间隔扫描剩余 16 文件；四种容量都从冷缓存开始。
路径解析所需的目录块也计入访问。Windows 和 Linux 各重复 3 轮，
每轮均得到以下相同计数：

| 缓存容量（块） | hit | miss | 命中率 |
|---|---|---|---|
| 0 | 0 | 640 | 0% |
| 16 | 533 | 107 | 83.28125% |
| 64 | 613 | 27 | 95.78125% |
| 256 | 613 | 27 | 95.78125% |

该数据集工作集较小，64 块与 256 块的命中率相同是正常结果。
命中率统计不能替代整个图像处理系统的吞吐量、等待时间或加速比实验。
本机原始 CSV 在被忽略的 `build/cache-results.csv`、`build/cache-linux.csv`，
可用 README 中的命令重新生成。

## 交付状态

C 的第一周底层、业务存储适配及独立/真实 A/B 联调已完成。
A 的 HTTP 占位替换、D 正式 attempt 控制器、真实前端与下载路由仍需组内接入，
不能将测试程序内的提交/重派回调等同于正式服务已经连接。
以上是第一周验收范围。第二周存储恢复契约见 `ab-integration.md`。

## 依据用户压缩包的联合测试

输入：`ParallelVisionOS-feat-a-week1.zip` 与 `ParallelVisionOS-feat-b-week1.zip`。
比较后确认 A 包包含与 B 包一致的 Worker/IPC/算法/备份源码；使用 A 包未修改副本。

实际环境：Ubuntu 26.04.1 WSL2、GCC 15.2、CMake 4.2.3、OpenCV 4.10、
nlohmann-json 3.11.3、cpp-httplib 0.14.3 单头兼容包，Release。
系统 cpp-httplib 0.26 不支持 A 的 `Request::files`，故只对本次工程使用固定摘要旧版，
没有修改 A/B 代码或替换系统库。

复现命令见 `ab-integration.md`；运行结果为 **7/7 CTest 通过**：

| 测试名 | 结果 | 内容 |
|---|---|---|
| storage_acceptance | PASS | C 原有底层 12 组测试 |
| worker_integration | PASS | B 原有真实进程/IPC/图像测试 |
| offline_image_backup | PASS | B 原有备份测试 |
| a_scheduler | PASS | A 原有调度/会话/Worker 测试 |
| a_http_auth | PASS | A 原有 HTTP 鉴权/隔离及未接入响应测试 |
| abc_storage_integration | PASS | A/B 真实源代码与 C 业务存储闭环 |
| bc_real_disk_backup | PASS | B 原始备份脚本与 C 真实镜像 |

`abc_storage_integration` 的原始输出：

```text
policy=priority jobs=3 tiles=18 peak_busy=4 killed=1 pixel_difference=0 remount=OK
policy=fcfs jobs=3 tiles=18 peak_busy=4 killed=1 pixel_difference=0 remount=OK
policy=sjf jobs=3 tiles=18 peak_busy=4 killed=1 pixel_difference=0 remount=OK
manifest, 1-based IDs, same-size tile swaps, header/pixel hashes, duplicate protection: OK
failed upload cleanup, no false commit, final PNG failure preserves tiles: OK
A/B real sources + C storage integration: PASS
```

三种策略每种运行一次，共 9 作业、54 图块、3 次定向 Worker 终止。这是正确性联调，
不是正式性能实验；没有将其冒充每场景三轮性能统计。
三个操作为 blur/gray/invert，使用非整块尺寸 513×257 的真实随机像素图像。
最终 PNG 字节与 B 的串行参考编码一致，并在关闭镜像、重新挂载后读回一致。
测试还验证相同尺寸图块被互换、头部/像素损坏会被拒绝，以及无空间时不产生虚假完成数。

备份联调将包含原图、manifest、6 个真实图块和 PNG 的 C 镜像交给 B 原始脚本，
创建 `.pvb`，修改结果后恢复，检查镜像 SHA-256、目录/分配结构与所有图块和 PNG。
损坏备份被拒绝，目标镜像未被修改。明确验证 `.pvb` 不能直接作为 C 镜像挂载。

本机日志：`build-ab/Testing/Temporary/LastTest.log`。构建产物、解压源码及测试依赖
都被 `.gitignore` 排除。正式 HTTP 的上传到下载、D 前端和服务器崩溃续跑不在本次通过范围内。
