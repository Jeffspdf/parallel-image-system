# Parallel Image Processing & Fault Recovery System

OS Course Project (2026 Fall).

## 在 Ubuntu 启动

从仓库根目录运行。已有 g++ 和 make 时可直接运行启动脚本。

```sh
bash scripts/setup_ubuntu.sh
bash scripts/run_server.sh
```

`make` 生成 `build/server`、`build/fs_bench`、`build/verify_serial`、`build/bench_schedule` 和 `build/e2e_test`。启动脚本透传参数，例如 `bash scripts/run_server.sh --disk disk.img --bind 127.0.0.1 --workers 4 --port 8080 --cache-capacity 256`（如需从宿主机访问虚拟机，可加 `--bind 0.0.0.0`）。默认值与该示例相同，工作进程数至少为 4，缓存容量单位是块，设为 0 可关闭缓存。服务将当前工作目录中的 `frontend/` 托管到根路径。浏览器打开 `http://localhost:8080/`，管理员为 `admin / admin123`，普通用户为 `user1 / 123456` 和 `user2 / 123456`。API 以 [接口文档](docs/INTERFACE.md) 为准。集群详情仅管理员可见，普通用户的事件流按作业所有者过滤。

## 磁盘与恢复

镜像大小为 64 MiB，含 16,384 个 4 KiB 块和 4,096 个 inode。块 0、1 分别保存带校验和与代数的超级块。随后有两份各 98 块的元数据，每份包含 inode 位图、数据块分配位图与 inode 表。目录项通过 inode 内的父目录号与名称关联。数据块前 4 字节指向下一块，其余 4,092 字节存放内容。所有整数显式按小端编解码。

文件替换先分配新块，写入数据与备用元数据，调用 `fdatasync`，再发布新超级块并再次刷盘。挂载时选择校验通过且代数最大的副本。镜像通过 `flock` 独占，进程内的文件系统互斥锁保护路径解析、分配、提交及写穿式 LRU 缓存。作业提交时检查原图、尚未生成的图块、输出、inode 与元数据所需空间，空间不足返回 HTTP 507。

每个作业位于镜像内的 `/jobs/<job_id>/`，包含 `input.bmp`、`meta.json`、`tiles/tile_<id>.bmp` 和完成后生成的 `output.bmp`。元数据记录提交参数和各块尝试历史。重启时保留已提交图块，重新排队未完成图块。会话和事件游标属于当前服务进程，重启后需要重新登录并从 0 请求事件。

## 调度与像素约定

一个调度线程管理两条 FIFO 队列、工作槽和尝试状态，HTTP 线程通过同一把调度锁读取或修改它们。需要访问磁盘时先持有调度锁，再进入文件系统。每个工作进程通过 `fork` 和 `exec` 启动，经 Unix 域流套接字接收一项任务。帧前缀为 4 字节小端长度，任务与回复均携带作业号、图块号、尝试号。父进程积累完整回复并校验后提交图块。工作进程退出时通过 `waitpid` 回收，记录失败尝试，按原优先级重排并补充进程。

图块按行编号，从 0 开始。像素坐标以左上角为原点。网格分界取 `floor(i × 尺寸 / 网格数)`，每个图块至少含一个像素。灰度采用 `(299R + 587G + 114B) / 1000` 的整数商。反色逐通道计算 `255 - v`。模糊任务附带一圈原图像素，仅对原图范围内的邻居逐通道求整除均值。读取支持正、负 BMP 高度和行填充，输出为自底向上的 24 位 BMP。

## 验证与课堂演示

```sh
make all
./build/e2e_test
./build/verify_serial input.bmp output.bmp --operation blur
./build/fs_bench
./build/bench_schedule --workers 4
```

串行校验工具的两个文件参数分别为上传的原图和导出的结果。退出码 0 表示逐像素一致，1 表示尺寸或像素不同，2 表示输入错误。可将操作换为 `grayscale` 或 `invert`。缓存基准每轮使用同一块访问序列和独立冷缓存。调度基准使用相同的模拟到达时间和图块耗时，高优先级等待时间从提交计到首次派发，普通作业周转时间从提交计到最后一块完成。

在界面提交带 `demo_delay_ms` 的普通作业，等工作进程各自取到图块后提交高优先级作业。在管理员界面观察下一空闲进程优先领取高优先级图块。通过管理按钮或终端 `kill -9 <工作进程PID>` 终止忙碌进程，查看该块历史中的 `failed_killed` 和后继尝试，核对完成数及最终像素。用 Ctrl+C 停服，再以同一镜像启动，重新登录后可查看作业并再次导出结果。
