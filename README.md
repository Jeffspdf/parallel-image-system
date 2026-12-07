# Parallel Image Processing & Fault Recovery System

OS Course Project (2026 Fall).

## 在 Ubuntu 启动

从仓库根目录运行。已有 g++ 和 make 时可直接运行启动脚本。

```sh
bash scripts/setup_ubuntu.sh
bash scripts/run_server.sh
```

`make` 生成 `build/server`、`build/fs_bench`、`build/fs_test`、`build/verify_serial`、`build/bench_schedule` 和 `build/e2e_test`。启动脚本透传参数，例如 `bash scripts/run_server.sh --disk disk.img --bind 127.0.0.1 --workers 4 --port 8080 --cache-capacity 256 --policy priority`（如需从宿主机访问虚拟机，可加 `--bind 0.0.0.0`）。默认值与该示例相同，工作进程数至少为 4，缓存容量单位是块，设为 0 可关闭缓存。服务将当前工作目录中的 `frontend/` 托管到根路径。浏览器打开 `http://localhost:8080/`，管理员为 `admin / admin123`，普通用户为 `user1 / 123456` 和 `user2 / 123456`。API 以 [接口文档](docs/INTERFACE.md) 为准。集群详情仅管理员可见，普通用户的事件流按作业所有者过滤。

`--policy priority` 是默认策略，已入队的高优先级图块先于普通图块派发。`--policy fifo` 将所有图块按到达顺序放入普通队列，作业仍保留提交时的优先级。两种策略都允许已派发的图块运行到结束。

## 磁盘与恢复

镜像大小为 64 MiB，含 16,384 个 4 KiB 块和 4,096 个 inode。块 0、1 分别保存带校验和与代数的超级块。随后有两份各 98 块的元数据，每份包含 inode 位图、数据块分配位图与 inode 表。目录项通过 inode 内的父目录号与名称关联。数据块前 4 字节指向下一块，其余 4,092 字节存放内容。所有整数显式按小端编解码。

文件替换先分配新块，写入数据与备用元数据，调用 `fdatasync`，再发布新超级块并再次刷盘。挂载时选择校验通过且代数最大的副本。镜像通过 `flock` 独占，进程内的文件系统互斥锁保护路径解析、分配、提交及写穿式 LRU 缓存。作业提交时检查原图、尚未生成的图块、输出、inode 与元数据所需空间，空间不足返回 HTTP 507。

每个作业位于镜像内的 `/jobs/<job_id>/`，包含 `input.bmp`、`meta.json`、`tiles/tile_<id>.bmp` 和完成后生成的 `output.bmp`。元数据记录提交参数和各块尝试历史。重启时保留已提交图块，重新排队未完成图块。会话和事件游标属于当前服务进程，重启后需要重新登录并从 0 请求事件。

管理员携带 Bearer token 调用以下端点，请求体可留空。普通账号调用两者均返回 HTTP 403。

| 端点 | 行为与返回值 |
| --- | --- |
| `POST /api/fs/backup` | 在超级块保留区记录覆盖整盘的 CRC-64 校验值，将镜像写入 `<disk_path>.bak.tmp`，刷盘后原子重命名为 `<disk_path>.bak`，再刷父目录。返回 `backup_path`、`size_bytes`、`generation`、`timestamp_ms`。 |
| `POST /api/fs/restore` | 在同目录暂存盘上检查尺寸、整盘校验值、超级块、元数据和作业 JSON，并准备恢复队列。带锁暂存盘原子替换现盘后刷父目录，同时切换作业并回收旧 worker。缺少整盘校验值的旧备份需从可信现盘重新生成。返回 `restored_from`、`generation`、`restored_jobs`。备份缺失返回 404，校验失败返回 400。 |

在 `GET /api/cluster/status` 中，`policy` 表示当前策略，`fs_stats.generation` 是现盘代数。`fs_stats.has_backup` 与 `fs_stats.backup_path` 指示备份是否存在及默认位置，`fs_stats.backup_generation` 在无备份时为 `null`。管理员事件流记录 `FS_BACKUP` 和 `FS_RESTORE`。

## 调度与像素约定

一个调度线程管理两条 FIFO 队列、工作槽和尝试状态，HTTP 线程通过同一把调度锁读取或修改它们。需要访问磁盘时先持有调度锁，再进入文件系统。每个工作进程通过 `fork` 和 `exec` 启动，经 Unix 域流套接字接收一项任务。帧前缀为 4 字节小端长度，任务与回复均携带作业号、图块号、尝试号。父进程积累完整回复并校验后提交图块。工作进程退出时通过 `waitpid` 回收，记录失败尝试，按原优先级重排并补充进程。

图块按行编号，从 0 开始。像素坐标以左上角为原点。网格分界取 `floor(i × 尺寸 / 网格数)`，每个图块至少含一个像素。灰度采用 `(299R + 587G + 114B) / 1000` 的整数商。反色逐通道计算 `255 - v`。模糊任务附带一圈原图像素，仅对原图范围内的邻居逐通道求整除均值。读取支持正、负 BMP 高度和行填充，输出为自底向上的 24 位 BMP。

## 验证与课堂演示

```sh
make all
make test   # 依次运行 fs_test、e2e_test、fs_bench、调度模拟、实机调度对比
./build/verify_serial input.bmp output.bmp --operation blur
make clean  # 清理构建产物
```

串行校验工具的两个文件参数分别为上传的原图和导出的结果。退出码 0 表示逐像素一致，1 表示尺寸或像素不同，2 表示输入错误。可将操作换为 `grayscale` 或 `invert`。缓存基准每轮使用同一块访问序列和独立冷缓存。调度基准使用相同的模拟到达时间和图块耗时，高优先级等待时间从提交计到首次派发，普通作业周转时间从提交计到最后一块完成。

| 可选拓展 | Ubuntu 验收方法 |
| --- | --- |
| 1 · LRU 块缓存 | `./build/fs_bench` 对 0、8、32、64、256 块缓存分别重放 8192 次读取，打印命中、未命中次数及命中率。 |
| 2 · 调度策略 | `./build/bench_schedule --workers 4` 输出模拟结果。加 `--live` 后在内核分配的独立回环端口分别运行 FIFO 和优先级服务，按同一时间表提交两个普通 4×4 和两个高优 2×2 作业，每块延时 120 ms。表中两列分别从真实首次派发事件和作业完成时间计算，单位为毫秒。 |
| 3 · 宕机续跑 | `./build/e2e_test` 在独立回环端口启动服务，等 4×4 作业至少完成两块后强杀服务主进程，用同一镜像重启。测试逐项比较已完成块的 BMP 和尝试历史，检查新派发记录，并串行校验最终像素。 |
| 4 · 在线整盘备份与恢复 | `./build/fs_test` 检查文件字节和元数据损坏拒绝路径。`./build/e2e_test` 检查权限、状态字段和事件，在备份后提交的新作业运行时恢复，检查作业回滚、进程池换新和已有输出的字节一致性。 |

`fs_test` 还检查跨块读写、并发覆盖、删除回收、重挂载和写满后的恢复，成功时打印 `ALL FS TESTS PASSED!`。`e2e_test` 还检查双用户并发提交、优先派发、worker 强杀补员与重试、正常重启和 HTTP 507。验收和实机基准使用临时磁盘，退出时清理临时目录和子进程。

## 跨终端局域网演示（Ubuntu 虚拟机）

默认仅监听 `127.0.0.1` 以避免暴露演示账号。如需从宿主机或同一局域网内其他电脑（如教师演示端）访问：

1. 启动时指定 `--bind 0.0.0.0`：`bash scripts/run_server.sh --bind 0.0.0.0 --port 8080`。
2. **Bridged（桥接）模式**：在虚拟机内执行 `hostname -I` 获取局域网 IP，其他电脑直接访问 `http://<虚拟机IP>:8080/`。
3. **VirtualBox NAT 模式**：在虚拟机网络设置中添加端口转发规则（宿主机 TCP `8080` → 虚拟机 TCP `8080`），宿主机访问 `http://127.0.0.1:8080/`，同局域网设备访问 `http://<宿主机局域网IP>:8080/`（需允许 Windows 防火墙放行 8080 端口，且路由器未开启客户端隔离）。
4. 本服务为明文 HTTP，仅适用于课堂局域网演示，请勿直接暴露到公网。

在界面提交带 `demo_delay_ms` 的普通作业，等工作进程各自取到图块后提交高优先级作业。在管理员界面观察下一空闲进程优先领取高优先级图块。通过管理按钮或终端 `kill -9 <工作进程PID>` 终止忙碌进程，查看该块历史中的 `failed_killed` 和后继尝试，核对完成数及最终像素。用 Ctrl+C 停服，再以同一镜像启动，重新登录后可查看作业并再次导出结果。
