# Linux 相机图像采集与流媒体传输系统

一个面向**嵌入式 Linux 应用开发 / 相机软件**岗位的实战项目。

- **采集**：V4L2（Linux 标准视频采集接口）
- **编码**：FFmpeg / libx264（H.264）
- **推流**：RTSP/RTP（自实现 RTP 打包 + 最小 RTSP 服务端）
- **架构**：多线程流水线（采集 → 帧队列 → 编码 → 推流）；帧队列支持**无锁 SPSC（默认）**与**互斥锁 + 条件变量**两种实现，可切换对比

> 当前进度：采集/编码/推流、LCSP/1 控制协议（M1–M4）已完成；**无锁 SPSC 已接入流水线并默认启用**，量化结果见下方「量化数据与基准」。

---

## 目录结构

```
linux-camera-stream/
├── CMakeLists.txt
├── docs/control_protocol.md      # LCSP/1 控制协议设计
├── deploy/lcspd.service.in       # systemd 服务模板（开机自启动）
├── deploy/logrotate.d/lcspd      # 日志轮转配置（按周或 10MB，保留 4 份）
├── bench/bench_queue.cpp         # 队列基准：locked vs spsc 吞吐/时延 + 过载模拟
├── src/
│   ├── camera_capture.h/.cpp     # V4L2 采集（mmap 多缓冲）
│   ├── ring_buffer.h             # 加锁环形缓冲区（mutex + 条件变量）
│   ├── spsc_ring_buffer.h        # 无锁 SPSC 环形队列（atomic + acquire/release）
│   ├── frame_queue.h             # 帧队列统一接口 + locked/spsc 两种适配器
│   ├── capture_pipeline.h/.cpp   # 多线程采集流水线（默认 SPSC 队列）
│   ├── h264_encoder.h/.cpp       # H.264 编码器（YUYV→YUV420P→H.264）
│   ├── rtsp_pusher.h/.cpp        # FFmpeg libavformat 推流器（外部 RTSP）
│   ├── rtsp/                     # 自实现 RTP 打包器 + 最小 RTSP 服务端
│   ├── protocol/                 # LCSP/1 帧编解码 + TLV
│   ├── service/                  # CameraService + ControlServer
│   ├── client/camera_client.*    # 控制面客户端库
│   ├── tools/camera_cli.cpp      # 控制面 CLI
│   ├── service_main.cpp          # camera_control_server 入口
│   └── main.cpp                  # capture_stream 入口
├── tests/                        # 协议/RTP/环形缓冲区/帧队列单测
└── scripts/
    ├── setup_virtual_camera.sh   # 搭建 v4l2loopback 虚拟摄像头
    ├── bench_stream.sh           # 端到端基准（fps/丢帧/CPU/RSS/编码耗时/P95）
    ├── bench_soak.sh             # 长时间稳定性测试（soak，默认 10 分钟）
    └── install_systemd.sh        # 安装并启用 lcspd.service
```

---

## 环境要求

- Ubuntu（虚拟机 / 物理机均可）
- 依赖：`g++`、`cmake`、`v4l-utils`、`ffmpeg`、`libx264-dev`、`libswscale-dev`

```bash
sudo apt-get update
sudo apt-get install -y build-essential cmake v4l-utils ffmpeg \
    libx264-dev libavcodec-dev libavutil-dev libswscale-dev libavformat-dev
```

---

## 快速开始（第 3 周）

### 1. 准备虚拟摄像头（无硬件方案）

```bash
# 加载 v4l2loopback 模块
sudo modprobe v4l2loopback devices=1 video_nr=0 exclusive_caps=1
ls -l /dev/video0   # 确认存在

# 生成测试视频（裸 YUV）
ffmpeg -f lavfi -i testsrc=duration=60:size=640x480:rate=25 \
       -pix_fmt yuyv422 -f rawvideo /tmp/sample.yuv

# 终端 1：喂流（保持运行）
ffmpeg -re -f rawvideo -pixel_format yuyv422 -video_size 640x480 \
       -stream_loop -1 -i /tmp/sample.yuv -pix_fmt yuyv422 -f v4l2 /dev/video0
```

### 2. 编译

```bash
mkdir -p build && cd build
cmake ..
make
```

### 3. 运行采集 + 编码 + 推流

```bash
# 只写文件
./capture_stream /dev/video0 640 480 /tmp/output.h264 - 8 1000

# 只推流（需先启动 RTSP 服务器，见下文）
./capture_stream /dev/video0 640 480 - rtsp://127.0.0.1:8554/live 8 1000
```

参数：设备 / 宽 / 高 / 输出文件(-为不写) / RTSP地址(-为不推流) / 帧队列容量(帧) / 码率(kbps) / 队列类型(spsc|locked，默认 spsc)

按 **Ctrl+C** 停止，会打印总帧数并冲刷编码器。例如用加锁队列对比：`./capture_stream /dev/video0 640 480 /tmp/out.h264 - 8 1000 locked`。

### 4. 验证 H.264 文件

```bash
ffplay /tmp/output.h264
```

### 5. RTSP 推流验证（第 4 周）

先启动一个 RTSP 服务器（用 MediaMTX，最省事）：

```bash
# 安装 MediaMTX
wget https://github.com/bluenviron/mediamtx/releases/latest/download/mediamtx_linux_amd64.tar.gz
tar xzf mediamtx_linux_amd64.tar.gz
./mediamtx   # 默认监听 8554 端口
```

另开终端运行推流程序（`rtsp://127.0.0.1:8554/live`），再用 ffplay 拉流：

```bash
ffplay rtsp://127.0.0.1:8554/live
```

能看到实时画面，整条"采集→编码→推流→拉流"链路就打通了。

---

## 学习要点（面试要讲）

### 第 1 周：V4L2
1. **采集流程**：`open` → `VIDIOC_QUERYCAP` → `VIDIOC_S_FMT` → `VIDIOC_REQBUFS` → `mmap` → `VIDIOC_QBUF/DQBUF` → `VIDIOC_STREAMON/OFF`。
2. **为什么用 mmap 不用 read**：零拷贝，避免内核到用户态的内存搬运。
3. **为什么多缓冲（4 个）**：采集和处理并行，避免丢帧；少于 2 个无法工作。

### 第 2 周：多线程 + 环形缓冲区
4. **生产者-消费者模型**：采集线程（生产者）/ 处理线程（消费者）。
5. **环形缓冲区**：固定数组循环使用，`count` 区分满/空，条件变量避免忙等。
6. **优雅退出**：原子标志 + join，安全回收线程。

### 第 3 周：H.264 编码
7. **YUYV(4:2:2) vs YUV420P(4:2:0)**：编码器输入要求 420，需 sws_scale 转换。
8. **H.264 编码流程**：`avcodec_send_frame` / `avcodec_receive_packet`。
9. **I/P/B 帧与 GOP**：I 帧是关键帧，GOP 决定 I 帧间隔。

### 第 4 周：RTSP 推流
10. **RTSP vs RTP**：RTSP 负责控制信令（建立/播放/暂停），RTP 负责传输媒体数据。
11. **推流流程**：`avformat_alloc_output_context2` → `avio_open` → `avformat_write_header` → `av_interleaved_write_frame` → `av_write_trailer`。
12. **SPS/PPS（extradata）**：H.264 编码参数集，推流封装头必须携带，否则拉流端无法解码。

---

## 后续周计划

| 周次 | 目标 |
|------|------|
| 第 1 周 | V4L2 采集单帧 ✅ |
| 第 2 周 | 多线程流水线 + 环形缓冲区 ✅ |
| 第 3 周 | FFmpeg 编码 H.264 ✅ |
| 第 4 周 | RTSP 推流 + 完整联调 ✅ |

---

## 协议深化（进行中）：相机私有控制协议 LCSP/1

设计文档见 [`docs/control_protocol.md`](docs/control_protocol.md)。

- `src/protocol/protocol.h`：帧头/命令/状态码/TLV tag 常量定义
- `src/protocol/tlv.h/.cpp`：TLV 编解码（u8/u16/u32/u64/i32/string/container）
- `src/protocol/frame_codec.h/.cpp`：16B Header + payload + CRC32 编解码，支持 TCP 流式半包/粘包拆帧
- `src/service/camera_service.h/.cpp`：流状态机、协议请求分发、CapturePipeline 启停与状态快照
- `src/service/control_server.h/.cpp`：LCSP/1 TCP 服务端（连接管理、拆帧、请求/响应）
- `src/client/camera_client.h/.cpp`：客户端库（后台接收线程、seq 匹配、超时、断线清理）
- `src/tools/camera_cli.cpp`：控制面 CLI 工具
- `src/service_main.cpp`：`camera_control_server` 守护进程入口
- `tests/test_protocol.cpp`：协议层单元测试（CRC、TLV、帧往返、错误帧、流式拆帧）

构建并运行测试（需要 CMake）：

```bash
cd build
cmake ..
make test_protocol
./test_protocol
# 或 ctest --output-on-failure
```

当前进度：**M1 协议编解码**、**M2 最小控制闭环**、**M3 相机参数控制 + 事件广播**、**M4 内置 RTSP/RTP 推流（最小）**。

### M4 新增内容（自实现 RTP 打包 + 最小 RTSP 服务端）

- `src/rtsp/rtp_packetizer.h/.cpp`：H.264 Annex-B 拆 NAL、单 NAL / FU-A 分片、RTP 头（PT=96、90kHz 时间戳、seq、marker、SSRC）；`tests/test_rtp_packetizer.cpp` 单测；
- `src/rtsp/rtsp_server.h/.cpp`：内置 RTSP 服务端，支持 `OPTIONS / DESCRIBE / SETUP / PLAY / PAUSE / TEARDOWN / GET_PARAMETER`，UDP 单播 RTP；DESCRIBE 返回 SDP（带 SPS/PPS 的 `sprop-parameter-sets`）；从编码码流提取 SPS/PPS；
- `CapturePipeline` 新增 `setEncodedCallback()`，编码线程输出 H.264 后交给内置 RTSP 服务端；
- `CameraService` 在 `STREAM_START` 时启动内置 RTSP 服务（默认端口 8554），`STREAM_URL` 返回 `rtsp://<rtsp-host>:<port>/live`；外部 `--rtsp` 仍保留并优先于内置服务；
- `service_main` 新增 `--rtsp-port <port>`（默认 8554，0 关闭内置服务）、`--rtsp-host <host>`（默认 127.0.0.1）。

> M4 当前限制：RTSP 仅实现 UDP 单播（TCP interleaved 返回 461）；无认证；RTSP 服务端每次 `STREAM_START` 时启动、`STREAM_STOP` 时停止。

### M4 验证步骤

```bash
cd /mnt/hgfs/linux-camera-stream/build
cmake .. && make -j4 camera_control_server camera_cli test_protocol test_rtp_packetizer
./test_protocol
./test_rtp_packetizer
```

1. 终端 A 保持虚拟摄像头喂流；
2. 终端 B 启动控制服务（默认内置 RTSP 8554；若端口被占用加 `--rtsp-port 8555`）：

```bash
./camera_control_server --port 9000 --dev /dev/video0 \
    --width 640 --height 480 --fps 25 --kbps 1000 --out /tmp/lcsp.h264
```

3. 终端 C `start` 并拿 `STREAM_URL`：

```bash
./camera_cli 127.0.0.1 9000 start
# 预期 stream started: state=STREAMING url=rtsp://127.0.0.1:8554/live
```

4. 终端 D 拉流：

```bash
ffplay rtsp://127.0.0.1:8554/live
# 或 VLC 打开同一地址；可同时开客户端，Ctrl+C 结束
```

5. 终端 C `stop` 后服务端关闭内置 RTSP；可再次 `start` 重启。

### 无锁 SPSC 队列已接入流水线（默认启用）

- `src/spsc_ring_buffer.h`：单生产者单消费者无锁队列，容量为 2 的幂，单调 `head/tail` + `atomic` acquire/release，head/tail 缓存行隔离；
- `src/frame_queue.h`：统一 `IFrameQueue` 接口与两个适配器：
  - `LockedFrameQueue`：封装 `RingBuffer`（mutex + 条件变量），满则阻塞、零丢帧；
  - `SpscFrameQueue`（默认）：封装 `SpscRingBuffer`，**满时立即返回 `Full`**，流水线丢弃刚采到的这一帧并计入 `dropped`，**采集线程不会被编码慢拖住**；空队列等待采用 `yield + 25~400us 退避睡眠`，避免 25fps 下空转 CPU；容量自动向上取整为 2 的幂；
- `CapturePipeline` 默认使用 `QueueMode::Spsc`；`camera_control_server --queue locked` 或 `capture_stream ... locked` 可切回加锁版做对比；
- 运行时日志：启动时打印队列类型/容量/满队列策略；每秒打印 `采集 / 已编码 / 帧率 / 丢帧 / 编码耗时(ms/帧)`；
- 统计口径：`actual_fps` 按**已编码帧数**计算（`processedFrames`）；`droppedFrames()` = 抓帧/编码失败 + 队列满丢弃的新帧（`queueDroppedFrames()`）；
- 压测钩子：`LCSP_ENCODE_DELAY_MS=50` 时处理线程每帧额外等待 50ms，用于模拟慢编码（默认不设置，不影响正常运行）。
- `tests/test_frame_queue.cpp`：覆盖容量取整、SPSC 满时返回 `Full`、关闭后排空、locked `close()` 唤醒阻塞 `pop`、10 万帧多线程校验，本地结果 **30/30 checks passed**。

---

### M3 新增内容

- `CameraCapture` 新增 V4L2 控制接口：`openForControl()`、`queryControl()`、`getControl()`、`setControl()`（`VIDIOC_QUERYCTRL` / `VIDIOC_G_CTRL` / `VIDIOC_S_CTRL`）；
- 参数映射：`ParamId::Exposure` → `V4L2_CID_EXPOSURE_ABSOLUTE`（回退 `V4L2_CID_EXPOSURE`）；`Gain` → `V4L2_CID_GAIN`；`Brightness` → `V4L2_CID_BRIGHTNESS`；
- `GET_PARAM_CAPABILITIES` 返回设备实际支持的控制项范围（`PARAM_DESC`）；
- `GET_PARAM` / `SET_PARAM` 在 **STREAMING** 状态下读写真实 V4L2 控制项；
- 事件广播：`EVENT_STREAM_STATE`（start/stop/error）、`EVENT_PARAM_CHANGED`、`EVENT_STREAM_STATS`（约 1 秒一次，由 ControlServer 定时构造）；
- 客户端 CLI 新增 `watch [seconds]` 监听事件。

> M3 说明：`GET_PARAM` / `SET_PARAM` 需要先 `start`（STREAMING）才能访问相机控制项，IDLE 下返回 `INVALID_STATE`；`GET_PARAM_CAPABILITIES` 在没有流时通过临时打开设备查询，若设备不可访问则返回空列表。若 `v4l2loopback` 未暴露控制项，`caps` 会为空，可用 `v4l2-ctl -d /dev/video0 --list-ctrls` 确认设备是否有控制项。

### M2 运行示例

```bash
# 1. 启动控制服务（先用现有外部 RTSP 推流或本地写文件）
#    没有启动摄像头时，服务照样能响应 ping/info/status；start 会返回 IO_ERROR
./camera_control_server --port 9000 \
    --dev /dev/video0 --width 640 --height 480 --fps 25 --kbps 1000 \
    --out /tmp/lcsp.h264

# 2. 另开终端执行客户端命令
./camera_cli 127.0.0.1 9000 ping
./camera_cli 127.0.0.1 9000 info
./camera_cli 127.0.0.1 9000 caps
./camera_cli 127.0.0.1 9000 status
./camera_cli 127.0.0.1 9000 config 640 480 25 1000000
./camera_cli 127.0.0.1 9000 start
./camera_cli 127.0.0.1 9000 status
./camera_cli 127.0.0.1 9000 stop
```

> 若要在 `start` 后真正产出流，需要先按上文准备好虚拟摄像头/真实摄像头；`--out` 会写 H.264 文件，`--rtsp` 会推给外部 RTSP 服务器。  
> 内置 RTSP 服务端已在 M4 实现；`GET_PARAM/SET_PARAM` 需在 STREAMING 状态下使用。

### M3 事件与参数验证

```bash
# 终端 A：先开始监听事件
./camera_cli 127.0.0.1 9000 watch 15

# 终端 B：启动/查询/停止，终端 A 会打印 EVENT_STREAM_STATE / EVENT_STREAM_STATS
./camera_cli 127.0.0.1 9000 start
sleep 3
./camera_cli 127.0.0.1 9000 caps
./camera_cli 127.0.0.1 9000 get 1
./camera_cli 127.0.0.1 9000 set 1 300
./camera_cli 127.0.0.1 9000 stop
```

---

## 量化数据与基准

### 1. 队列基准（bench_queue，本机实测）

构建与运行：

```bash
cd build
cmake ..
make -j4 bench_queue test_frame_queue
./bench_queue                  # 吞吐 + 时延 + 过载模拟
./bench_queue --no-sim         # 只跑吞吐/时延
```

本机环境：**Windows 11 / Intel i9-12900H / MinGW g++ 16.1.0 / `-O2 -pthread` / 2 线程**（Ubuntu 上重跑趋势一致，绝对数值会不同）。

**吞吐**（`uint64_t` token，capacity=1024，2,000,000 条，3 轮取中位数）：

| 队列 | 吞吐 | 单次 handoff | 相对加速 |
|---|---:|---:|---:|
| locked（mutex + condvar） | 7.70 Mops/s | 129.83 ns/item | 1.0x |
| spsc（atomic + acquire/release） | 55.33 Mops/s | 18.07 ns/item | **7.18x** |

**单条消息时延**（push → pop，capacity=64，n=200,000，3 轮取中位数）：

| 队列 | avg | p50 | p99 | max |
|---|---:|---:|---:|---:|
| locked | 11.29 us | 9.30 us | 71.10 us | 245.50 us |
| spsc | **1.22 us** | **0.60 us** | **6.10 us** | 237.30 us |

> SPSC 的 max 与 locked 同量级（约 240us），来自操作系统调度/线程抢占的尾延迟，不是队列本身的开销；微基准中 SPSC 空/满时采用 spin+yield 忙等以测数据结构极限，流水线里则用 `SpscFrameQueue` 的退避睡眠避免空闲空转。

**流水线过载模拟**（真实 `IFrameQueue` 适配器，25fps / 40ms 节拍，614,400B/帧，容量 8，3 秒/轮，消费者用 CPU 忙等模拟编码耗时）：

| 场景 | 队列 | 采集帧 | 采集 fps | 消费帧 | 输出 fps | 队列丢帧 | 背压行为 |
|---|---|---:|---:|---:|---:|---:|---|
| 正常（5ms/帧） | locked | 76 | 25.33 | 76 | 25.33 | 0 | 满则阻塞采集 |
| 正常（5ms/帧） | spsc | 76 | 25.23 | 76 | 25.24 | 0 | 不阻塞采集（满则丢新帧） |
| 过载（50ms/帧） | locked | 69 | 22.98 | 69 | 20.28 | 0 | 采集被背压拖慢到输出速度 |
| 过载（50ms/帧） | spsc | 77 | **25.27** | 69 | 20.26 | **8** | 采集保持 25fps，超出部分丢新帧 |

> 过载场景下 locked 队列靠**阻塞采集**换来 0 丢帧（3 秒内采集帧率从 25fps 降到约 23fps，稳定后约等于输出速度 20fps）；spsc 则**保持采集节拍**（25fps 不掉），把编码来不及消费的帧丢掉并计数（3 秒累计 8 帧，稳定后约 5 帧/秒）。这就是「可靠性（不丢帧）」和「实时性（采集不被拖慢）」的取舍；正常负载下两者均为 25fps、0 丢帧。

### 2. 端到端实测（Ubuntu + 虚拟摄像头，含真实编码 CPU）

`scripts/bench_stream.sh` 依次用 `--queue locked` 和 `--queue spsc` 启动 `camera_control_server`，采样 `camera_cli status` 的 `actual_fps / frames / dropped`，并从 `/proc/<pid>` 统计进程 CPU%、RSS，同时汇总服务端日志里的「编码耗时 ms/帧」：

```bash
# 终端 A 保持喂流（见上文 v4l2loopback）
cd /mnt/hgfs/linux-camera-stream
bash scripts/bench_stream.sh 15 0 8    # 正常负载：15 秒采样，不模拟慢编码
bash scripts/bench_stream.sh 15 50 8   # 高负载：模拟编码 50ms/帧（超过 25fps 的 40ms 预算）
```

**Ubuntu 实测结果**（VMware 虚拟机 + `v4l2loopback` 640×480@25fps 测试源；每轮 15 秒采样 + 2 秒预热，累计帧从 `start` 起算）：

正常负载（`bench_stream.sh 15 0 8`）：

| 队列 | 平均 fps | fps 范围 | 累计帧 | 丢帧 | CPU 均值% | CPU 峰值% | RSS(MB) | 编码 ms/帧 |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| locked | 24.99 | 24.91~25.05 | 439 | 0 | 3.6 | 4.9 | 38.6 | 1.03 |
| spsc | 24.99 | 24.95~25.02 | 437 | 0 | 5.0 | 7.0 | 38.8 | 0.96 |

高负载（`bench_stream.sh 15 50 8`，`LCSP_ENCODE_DELAY_MS=50` 模拟编码 50ms/帧，超过 25fps 的 40ms 帧预算）：

| 队列 | 平均 fps | fps 范围 | 累计帧 | 丢帧 | CPU 均值% | CPU 峰值% | RSS(MB) | 编码 ms/帧 |
|---|---:|---|---:|---:|---:|---:|---:|---:|
| locked | 19.50 | 19.42~19.56 | 349 | 0 | 3.0 | 4.0 | 44.0 | 1.03 |
| spsc | 19.42 | 18.85~19.55 | 442 | 91 | 4.0 | 8.6 | 44.1 | 1.24 |

结论：

- **正常负载**：两种队列都稳定 25fps（波动 < 0.15fps）、0 丢帧；真实 libx264 编码约 **1.0 ms/帧**，进程 CPU 均值 3.6%~5.0%、峰值 7.0%，RSS 约 38.7MB，说明当前档位编码远未成为 CPU 瓶颈，SPSC 的「满则丢新帧」在正常情况下不触发；
- **高负载**：编码被拖到 50ms/帧后，输出能力降到约 19.5fps。`locked` 通过**阻塞采集**把累计采集压到 349 帧、换 0 丢帧；`spsc` 采集端仍保持约 25fps（累计 442 帧），把编码来不及消费的 **91 帧**丢弃并计数，输出仍约 19.4fps——与前面的过载模拟结论一致；
- **CPU/内存**：高负载下 CPU 均值反而更低（3.0%~4.0%，因为 50ms 是 sleep 模拟、不占 CPU），峰值 8.6%；RSS 稳定在 44MB 左右，15 秒内无明显增长；
- spsc 的 CPU 略高于 locked，来自空队列的退避轮询等待，但峰值仍低于 10%；`编码 ms/帧` 统计的是 `H264Encoder::encode()` 本身，不含模拟延迟。

**编码延迟分布（P95 统计）**：`CapturePipeline` 保留最近 600 帧编码耗时，每秒计算 avg / P95 / P99 / max，并通过 `status` / `EVENT_STREAM_STATS` 暴露。640×480@25fps 稳定运行后 `camera_cli status` 实测一组数据（单位 ms）：

| 指标 | 数值 |
|---|---:|
| 编码平均 | 0.84 |
| P95 | 1.39 |
| P99 | 2.28 |
| 最大 | 4.34 |

即正常档位下单帧编码平均约 0.8~1.0ms，P95 约 1.4ms；`scripts/bench_stream.sh` 的汇总表也已增加 `P95(ms)` 列，可在 Ubuntu 上重新运行采集完整对照数据。

---

## 设备断连重连与 systemd 服务

### 1. 相机断连自动重连（CapturePipeline）

- **判定**：`grabFrame` 连续失败达到阈值判定断连（默认 10 次；select 超时 100ms/次，约 1s；ioctl 直接报错则更快触发）；
- **重连**：采集线程在 `m_cameraMutex` 保护下 `close()` 再 `open()`，打开失败按 500ms → 1s → 2s → 4s → 5s 指数退避重试；等待过程按 100ms 分片睡眠，`stop()` 可及时打断；
- **恢复**：`open()` 成功只算“已重新打开”，必须真正重新抓到帧才清除 `m_reconnecting`、增加 `reconnectCount`，并调用 `H264Encoder::requestKeyFrame()` 强制下一帧为 I 帧（让拉流端立刻恢复解码）；
- **并发保护**：`queryControl()` / `getControl()` / `setControl()` 与重连路径共用 `m_cameraMutex`，避免关闭设备时控制线程访问失效 fd；
- **日志**：
  ```text
  [Pipeline] 相机已重新打开（第 1 次尝试），等待恢复出帧...
  [Pipeline] 相机重连成功，已恢复出帧（累计 1 次）
  ```
  每秒状态行末尾新增 `重连=N`；断连等待期间不重复累加失败帧；
- **可调环境变量**（测试用）：`LCSP_RECONNECT_FAILS=10`、`LCSP_RECONNECT_BACKOFF_MS=500`、`LCSP_RECONNECT_BACKOFF_MAX_MS=5000`。

**用 v4l2loopback 验证重连**：

1. 保持喂流，启动 `camera_control_server`，`camera_cli start`，可用 `ffplay rtsp://127.0.0.1:8554/live` 拉流；
2. 在喂流终端按 Ctrl+C 停掉测试流：约 1s 后服务端日志出现 `相机已重新打开（第 1 次尝试），等待恢复出帧...`，之后每秒重复打开一次（设备节点还在，但无帧）；
3. 重新执行喂流命令：1s 内出现 `相机重连成功，已恢复出帧（累计 1 次）`，ffplay 画面恢复（下一帧被强制为 I 帧）；
4. 若设备节点直接消失（`open()` 失败），日志会显示 `相机重连失败（第 N 次），Xms 后重试...`，按指数退避持续尝试。

> 说明：没有真实硬件拔插时，v4l2loopback 设备节点不会消失，所以主要验证“无帧 → 判定断连 → 重开 → 来帧恢复”这条路径；`open()` 失败分支可拔掉真实 USB 摄像头验证。

### 2. systemd 服务（开机自启动）

仓库提供 `deploy/lcspd.service.in` 模板与 `scripts/install_systemd.sh` 安装脚本，`camera_control_server` 新增 `--auto-start`：进程启动后自动发一次 `STREAM_START`，无需客户端手动开始推流。

```bash
cd /mnt/hgfs/linux-camera-stream/build
cmake .. && make -j4 camera_control_server camera_cli
cd ..
sudo bash scripts/install_systemd.sh
```

脚本会按当前项目路径、端口（默认 9000）、设备（默认 `/dev/video0`）填充模板，写入 `/etc/systemd/system/lcspd.service`，安装 `/etc/logrotate.d/lcspd`，执行 `daemon-reload` → `enable` → `restart`，并打印服务状态与最近日志。

服务配置要点：

- `Type=simple`，`Restart=on-failure`、`RestartSec=2`，`StartLimitIntervalSec=60` / `StartLimitBurst=5`（避免摄像头不在时无限重启）；
- `ExecStart=.../camera_control_server ... --queue spsc --auto-start`；若启动时摄像头未就绪，auto-start 会打印失败日志但进程保持运行，设备出现后执行 `camera_cli stop` 再 `camera_cli start` 即可；
- `SupplementaryGroups=video` 允许访问 `/dev/video*`；
- **日志与轮转**：服务日志写入 `/var/log/lcspd/lcspd.log`（`LogsDirectory=lcspd` + `StandardOutput=append:`）；`/etc/logrotate.d/lcspd` 配置为按周或超过 10MB 轮转、保留 4 份、压缩，`copytruncate` 保证进程无需重启；`journalctl -u lcspd` 仍可查看 systemd 的启停/重启记录；
- `SIGTERM` 由服务端信号处理捕获，`systemctl stop/restart` 会走优雅退出流程。

常用管理命令：

```bash
systemctl status lcspd
systemctl restart lcspd
systemctl stop lcspd
tail -f /var/log/lcspd/lcspd.log            # 应用日志
journalctl -u lcspd -n 50 --no-pager        # systemd 启停记录
sudo logrotate -f /etc/logrotate.d/lcspd    # 手动触发一次轮转验证
ls -l /var/log/lcspd/                       # 轮转后应出现 .1 / .gz 文件
sudo systemctl disable --now lcspd          # 取消开机自启动并停止
```

注意事项：

- 项目位于 VMware 共享目录 `/mnt/hgfs/...` 时，开机阶段共享目录可能尚未挂载。要完整验证开机自启，建议先复制到虚拟机本地目录（如 `~/linux-camera-stream` 或 `/opt/linux-camera-stream`）重新编译后再运行安装脚本（脚本会给出提示）；
- 开机时若 `/dev/video0` 不存在，服务进程本身仍会启动（`ping` 可通），只是 auto-start 失败；真实 UVC 摄像头一般由 udev 自动创建节点；
- 安装前先停掉手动启动的 `camera_control_server`，避免 9000/8554 端口冲突。

### 3. RTSP 客户端会话管理与运行状态监控

**RTSP 会话管理**（`src/rtsp/rtsp_server.cpp`）：

- 会话超时：`SETUP` 响应返回 `Session: <id>;timeout=60`；收到该会话的 RTSP 保活请求或成功发送 RTP 都会刷新活跃时间。若 60s 内既无请求也没有 RTP 发送（如 SETUP 后未 PLAY、或 PAUSE 后长期空闲），服务端释放 RTP 端口并移除会话；
- 客户端上限：同时最多 **16** 个会话，第 17 个 `SETUP` 返回 `503 Service Unavailable` + `Retry-After: 5`；
- 空闲连接回收：尚未建立会话、30s 内无任何请求的控制连接会被关闭，避免线程泄漏；
- 异常断连：控制连接断开或收到 `TEARDOWN` 时立即清理会话。

验证：

```bash
# 同时开多个 ffplay 拉流，服务端日志会为每个客户端建立会话；关闭 ffplay 后打印 session closed
ffplay rtsp://127.0.0.1:8554/live &
ffplay rtsp://127.0.0.1:8554/live &

# 测试会话超时 / 客户端上限：可用环境变量缩短超时、降低上限后重启服务
LCSP_RTSP_SESSION_TIMEOUT=5 LCSP_RTSP_MAX_CLIENTS=1 \
    ./camera_control_server --port 9000 --dev /dev/video0 --auto-start
# 再开第 2 个 ffplay 会被 503 拒绝；PAUSE 后 5s 无请求也无 RTP，日志出现 session timeout
```

**运行状态监控**（LCSP/1 新增 TLV）：

`GET_STREAM_STATUS`（`camera_cli status`）和每秒 `EVENT_STREAM_STATS`（`camera_cli watch`）新增：

| TLV | 字段 | 含义 |
|---|---|---|
| 0x300C | RECONNECT_COUNT | 设备断连重连成功恢复次数 |
| 0x300D | RECONNECT_ATTEMPTS | 重开设备的尝试次数 |
| 0x300E | QUEUE_DROP_COUNT | SPSC 队列满丢弃的新帧数 |
| 0x300F | ENCODE_MS_X100 | 单帧编码平均耗时 ×100（0.01ms，最近 600 帧滚动窗口） |
| 0x3010 | ENCODE_P95_MS_X100 | 单帧编码耗时 P95 ×100 |
| 0x3011 | ENCODE_P99_MS_X100 | 单帧编码耗时 P99 ×100 |
| 0x3012 | ENCODE_MAX_MS_X100 | 单帧编码耗时最大值 ×100 |

每秒服务端日志也会输出 `编码耗时=avg ms/帧 编码P95=x ms 编码P99=y ms 编码最大=z ms`（窗口为最近 600 帧）；`scripts/bench_stream.sh` 已同步采集平均值与 P95。

`camera_cli status` 输出示例：

```text
state=STREAMING url=rtsp://127.0.0.1:8554/live 640x480 fps=25 bitrate=1000000 codec=H264 \
frames=1234 dropped=0 actual_fps=25.00 reconnect=0 reconnect_attempts=0 queue_drops=0 \
encode_ms=1.03 encode_p95_ms=1.20 encode_p99_ms=1.35 encode_max_ms=2.10
```

**日志轮转验证**：

```bash
# 服务运行产生日志后
sudo logrotate -f /etc/logrotate.d/lcspd
ls -l /var/log/lcspd/     # 预期出现 lcspd.log.1（或 .gz），服务仍在运行
```

### 4. 长时间稳定性测试（bench_soak.sh）

用于补齐“连续运行是否稳定”的数据，默认只跑 `spsc` 队列，每隔固定间隔采样一次：

```bash
# 先停掉 systemd 服务（占用 9000 端口），并保持喂流终端运行
sudo systemctl stop lcspd
cd ~/linux-camera-stream

# 15 分钟，每 5 秒采样，正常负载
bash scripts/bench_soak.sh 15 5 0

# 快速试跑 30 秒（验证脚本和流程）
DURATION_SEC=30 bash scripts/bench_soak.sh 1 2 0
```

脚本关闭内置 RTSP（`--rtsp-port 0`），只聚焦采集 + 编码流水线，采集并汇总：

- 帧率：平均 / 最小 / 最大；
- 帧数：采样期间采集帧数、丢帧、队列丢帧；
- 重连：恢复次数与尝试次数；
- CPU：平均 / 峰值（`/proc/<pid>/stat`）；
- RSS：起始 / 结束 / 峰值 / 变化量（判断长时间运行是否持续上涨）；
- 编码耗时：平均、P95 均值、P95 最大（`camera_cli status` 的 `encode_ms / encode_p95_ms`）。

结束时输出一张汇总表并写入 `/tmp/lcsp_soak_summary.txt`，逐次采样明细在 `/tmp/lcsp_soak.metrics`（列：`elapsed frames dropped fps reconnect reconnect_attempts queue_drops rss_kb cpu encode_ms encode_p95_ms`），服务端日志在 `/tmp/lcsp_soak.log`。

**15 分钟实测结果**（Ubuntu 虚拟机 + v4l2loopback，640×480 YUYV@25fps，`--queue spsc --rtsp-port 0 --out /dev/null`，每 5s 采样，共 180 次）：

| 指标 | 结果 |
|---|---|
| 运行时长 | 900 s（15.0 min），180 次采样 |
| 帧率 | 平均 25.00 fps，范围 24.88~25.08 fps |
| 帧数 | 采样期间采集 22558 帧（累计 22759），丢帧共 1，队列丢帧 0 |
| 重连 | 0 次（重连尝试 0 次） |
| CPU | 平均 5.5%，峰值 6.7% |
| RSS | 起始 38.5 MB → 结束 42.2 MB（+3.7 MB，峰值 42.2 MB） |
| 编码延迟 | 平均 0.90 ms，P95 均值 1.52 ms，P95 最大 2.01 ms |

结论：15 分钟连续采集 + 编码期间帧率稳定在 25fps（波动 ±0.08fps），无重连、无队列丢帧；编码平均 0.90ms、P95 最大 2.01ms，远低于 25fps 的 40ms 帧间隔预算；RSS 由启动后的 38.5MB 增至 42.2MB（+3.7MB，运行期内存池、编码器缓冲等一次性分配）后稳定在 42.2MB 附近，未见持续线性上涨。
（逐次采样的 RSS 曲线可用 `awk '{printf "t=%ss rss=%.1fMB\\n", $1, $8/1024}' /tmp/lcsp_soak.metrics` 查看。）
