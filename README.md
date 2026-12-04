# ParallelVisionOS

## A 模块

- [开发进度、构建和调度实验](docs/a-progress.md)
- [服务端与调度交接说明](docs/a-integration.md)
- [A 第二周进度与恢复接口边界](docs/a-week2-progress.md)


B 部分提供 Linux/C++17 多进程图像处理、串行参考、可重复的 Worker 故障演示及离线磁盘镜像备份。

在 Ubuntu 24.04 或使用该发行版的 WSL2 中构建。项目可放在 Windows E 盘，从 WSL 访问 `/mnt/e/ParallelVisionOS`。

```bash
sudo apt update
sudo apt install build-essential cmake libopencv-dev python3
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

下面用固定样例生成串行参考和经过两次 Worker 终止后重派的并行结果。

```bash
demo=build/src/worker/pv_worker_demo
"$demo" --sample blur build/serial.png --serial
"$demo" --sample blur build/recovered.png --faults 2 --seed 42 --delay-ms 100 | tee build/worker-events.log
cmp build/serial.png build/recovered.png
```

可将 `--sample` 换成图像路径。操作支持 `gray`、`invert`、`blur`。默认启动四个进程，
并在保存 PNG 前逐像素比较整图串行参考。演示输出包含 dispatch、terminate、exit、requeue、result
事件。示例的任务队列和提交状态在进程内存中，课程验收使用 A/C/D 集成后的服务端。

- [A/C/D 接口及联调步骤](docs/b-integration.md)
- [课程要求对应、计划调整与实验方法](docs/b-scope.md)

依赖 OpenCV 4 的 core、imgproc、imgcodecs，以及 Ubuntu 24.04 提供的 Linux/glibc 进程与 IPC 接口。
备份工具和其测试使用 Python 3 标准库。

B 部分提供 Linux/C++17 多进程图像处理、串行参考、可重复的 Worker 故障演示及离线磁盘镜像备份。

在 Ubuntu 24.04 或使用该发行版的 WSL2 中构建。项目可放在 Windows E 盘，从 WSL 访问 `/mnt/e/ParallelVisionOS`。

```bash
sudo apt update
sudo apt install build-essential cmake libopencv-dev python3
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

下面用固定样例生成串行参考和经过两次 Worker 终止后重派的并行结果。

```bash
demo=build/src/worker/pv_worker_demo
"$demo" --sample blur build/serial.png --serial
"$demo" --sample blur build/recovered.png --faults 2 --seed 42 --delay-ms 100 | tee build/worker-events.log
cmp build/serial.png build/recovered.png
```

可将 `--sample` 换成图像路径。操作支持 `gray`、`invert`、`blur`。默认启动四个进程，
并在保存 PNG 前逐像素比较整图串行参考。演示输出包含 dispatch、terminate、exit、requeue、result
事件。示例的任务队列和提交状态在进程内存中，课程验收使用 A/C/D 集成后的服务端。

- [A/C/D 接口及联调步骤](docs/b-integration.md)
- [课程要求对应、计划调整与实验方法](docs/b-scope.md)

依赖 OpenCV 4 的 core、imgproc、imgcodecs，以及 Ubuntu 24.04 提供的 Linux/glibc 进程与 IPC 接口。
备份工具和其测试使用 Python 3 标准库。
