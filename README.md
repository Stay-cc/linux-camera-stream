# Linux 相机图像采集与流媒体传输系统

一个面向**嵌入式 Linux 应用开发 / 相机软件**岗位的实战项目。

- **采集**：V4L2（Linux 标准视频采集接口）
- **编码**：FFmpeg / libx264（H.264）
- **推流**：RTSP/RTP
- **架构**：多线程流水线（采集 → 编码 → 推流）+ 环形缓冲区

> 当前进度：**第 4 周** —— 采集 + H.264 编码 + RTSP 推流（已完成）。

---

## 目录结构

```
linux-camera-stream/
├── CMakeLists.txt              # 构建脚本
├── src/
│   ├── camera_capture.h/.cpp   # V4L2 采集（mmap 多缓冲）
│   ├── ring_buffer.h           # 线程安全环形缓冲区（mutex+条件变量）
│   ├── capture_pipeline.h/.cpp # 多线程采集流水线
│   ├── h264_encoder.h/.cpp     # H.264 编码器（YUYV→YUV420P→H.264）
│   ├── rtsp_pusher.h/.cpp      # RTSP 推流器
│   └── main.cpp                # 入口
└── scripts/
    └── setup_virtual_camera.sh # 搭建 v4l2loopback 虚拟摄像头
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

参数：设备 / 宽 / 高 / 输出文件(-为不写) / RTSP地址(-为不推流) / 缓冲区容量(帧) / 码率(kbps)

按 **Ctrl+C** 停止，会打印总帧数并冲刷编码器。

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
