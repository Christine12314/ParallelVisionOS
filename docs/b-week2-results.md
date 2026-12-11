# B 第二周实验与验收记录

> 本页保留 2026-12-05 的历史实验。2026-12-10 动态策略已优化，当前参数、对接与新旧二进制对比见
> [B 动态进程池优化](b-dynamic-pool.md)。

2026 年 12 月 5 日，Ubuntu 24.04.1 LTS（WSL2），i7-14650HX，24 个逻辑 CPU 可用于测试，
GCC 13.3.0、OpenCV 4.6.0、CMake Release。B 独立测试 **3/3** 通过。
在 `6c1ebfe` 的 A/C/D 集成源码中加入本轮 B 代码后，完整测试 **10/10** 通过。

## 固定进程数对比

使用种子 1234 生成的 4097×3073 BGR 图像，每个作业 221 个图块。
每种算法和进程数组合运行 3 次，轮换进程数顺序，关闭演示延迟和故障注入。
每次输出与整图串行参考逐像素比较。下表为中位数，行内每项为图块/秒与按同轮单 Worker 计算的加速比。

| 操作 | 1 Worker | 2 Worker | 4 Worker | 8 Worker |
| --- | ---: | ---: | ---: | ---: |
| 灰度 | 1608 / 1.00× | 1871 / 1.16× | 2209 / 1.32× | 2047 / 1.20× |
| 反色 | 1493 / 1.00× | 1837 / 1.20× | 1794 / 1.20× | 1942 / 1.36× |
| 高斯模糊 | 1414 / 1.00× | 2010 / 1.48× | 1970 / 1.50× | 1507 / 1.07× |

测量从建池前到最后结果接收，包含启动、分块、IPC 和计算，不含解码、串行参考、拼接或 PNG 写入。
吞吐量与加速比各自取中位数，所用分母分别为该轮总耗时和该轮单进程基线。
本次 8 个 Worker 没有在所有算法上获益，图像传输、调度和启动成本也包含在耗时中。

## 固定池与动态池

对同一高斯模糊输入连续提交两个作业。第一个作业结束后等待 250ms，观察队列清空时的缩容。
两组都从 4 个 Worker 开始，均关闭演示延迟及注入，各运行 3 轮。动态实验上限 8，
5ms 采样、连续 2 次、15ms 冷却。短实验参数只由 CLI 显式开启。

| 模式 | 总吞吐量（图块/秒） | 活动阶段吞吐量（图块/秒） | 每次派发平均等待（ms） | 聚合 CPU 占用 | 目标进程数峰值 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 固定 | 996 | 2303 | 60.87 | 98.6% | 4 |
| 动态 | 914 | 1933 | 73.97 | 123.9% | 6 |

3 轮动态实验均观察到 `4→5→6→5→4→5→6`，两轮作业的 442 个图块均通过逐像素校验。
动态池在这个短批次上完成了伸缩，但启动和回收额外进程没有带来吞吐收益。
活动吞吐量排除作业间人为等待，总吞吐量包含等待。CPU 占用以父进程和已回收子进程的 CPU 时间
除以总耗时估计，可超过 100%。统计子进程时会包含末尾回收开销。

## 单次与连续故障

固定 4 个 Worker，1025×769 高斯模糊样例（20 个图块）。种子 42、43、44 分别执行一次
单故障和一次 6 次连续故障，连续注入间隔至少 35ms。故障实验开启 70ms 演示延迟，
以便在真实子进程忙碌时终止，恢复耗时包含这项延迟。固定种子控制候选选择，实际 PID 和时序由运行决定。

| 每轮注入 | 实际故障记录 | 终止至检测退出中位数（ms） | 退出至重新派发中位数（ms） | 退出至成功结果中位数（ms） |
| --- | ---: | ---: | ---: | ---: |
| 1 次 | 3 | 5.729 | 322.355 | 393.351 |
| 6 次 | 18 | 9.550 | 264.061 | 335.144 |

21 次故障都观察到退出、重排及递增 attempt 后的成功结果。6 轮均完成全部图块，最终像素差为零。
此处重派将失败图块插回就绪队列尾部，故重派耗时含等待，不能直接用于评价正式服务的恢复上限。

## 兼容与系统回归

- B 分支通过 `worker_integration`、`offline_image_backup` 和新增的 `worker_experiment_smoke`。
- A/C/D 集成基线 `6c1ebfe` 使用同一套 Worker 构建文件、演示程序和实验脚本通过 10 项测试，
  包括 `bc_real_disk_backup`（实际 inode 镜像备份恢复）、`d_recovery`（补位、去重、退出竞态）、
  `week1_http_e2e`（双用户上传、预览权限、管理员终止、终端终止、最终下载比对和满盘失败）。
  正式服务仍使用已有固定四进程入口。

## 复跑

```bash
cmake -S . -B build-week2 -DCMAKE_BUILD_TYPE=Release
cmake --build build-week2 --parallel 4
ctest --test-dir build-week2 --output-on-failure
python3 scripts/benchmark_worker.py build-week2/src/worker/pv_worker_demo \
  --repeats 3 --output build-week2/experiments
```

固定进程数实验可用 `--image /path/to/input.png` 替换默认的同种子合成输入。
动态和故障实验继续使用各自固定样例。原始数据为
[逐轮性能数据](evidence/b-week2/timings.csv)、
[进程池变化时间线](evidence/b-week2/pool_timeline.csv)、
[逐次故障恢复](evidence/b-week2/fault_recovery.csv) 和
[运行环境](evidence/b-week2/environment.json)。

集成复跑时，在研发仓库内检出 `6c1ebfe` 的独立工作区，将 B 的
`src/worker/CMakeLists.txt`、`src/worker/demo.cpp` 和 `scripts/benchmark_worker.py`
应用到该工作区，再使用 `-DPV_BUILD_HTTP_AUTH=ON` 构建并运行 CTest。
Ubuntu 依赖包括 `build-essential cmake libopencv-dev python3 pkg-config libcpp-httplib-dev nlohmann-json3-dev`，
本次使用的 cpp-httplib 版本为 0.14.3。

正式服务接入动态池和自动故障演示，以及服务端异常退出后的续跑，按
[A/C/D 接口说明](b-integration.md) 联调。
