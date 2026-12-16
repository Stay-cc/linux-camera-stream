#!/bin/bash
# ============================================================
# 搭建 v4l2loopback 虚拟摄像头（无硬件也能练 V4L2 采集）
# 作用：在系统里创建一个 /dev/video0 虚拟摄像头，
#       然后把一个视频文件"喂"给它，模拟真实摄像头输出。
# ============================================================
set -e

DEV="/dev/video0"
# 输出格式：YUYV（和代码里默认一致）
PIX_FMT="YUYV"
# 分辨率
WIDTH=640
HEIGHT=480
# 喂给虚拟摄像头的裸 YUV 视频文件（改成你自己的）
VIDEO_SRC="${1:-sample.yuv}"

echo "==> 步骤 1：安装依赖（v4l2loopback-dkms 内核模块 + ffmpeg）"
sudo apt-get update
sudo apt-get install -y v4l2loopback-dkms v4l2loopback-utils ffmpeg

echo "==> 步骤 2：加载 v4l2loopback 内核模块"
# exclusive_caps=1 让虚拟设备表现得像真实摄像头（支持 CAPTURE 能力）
sudo modprobe -r v4l2loopback 2>/dev/null || true
sudo modprobe v4l2loopback devices=1 video_nr=0 exclusive_caps=1

echo "==> 步骤 3：确认虚拟摄像头已创建"
ls -l "$DEV" || { echo "错误：$DEV 未创建"; exit 1; }

echo "==> 步骤 4：检查视频文件是否存在"
if [ ! -f "$VIDEO_SRC" ]; then
    echo "错误：找不到视频文件 $VIDEO_SRC"
    echo "请先用 ffmpeg 生成一个测试视频（注意是裸 YUV，不是 mp4），例如："
    echo "  ffmpeg -f lavfi -i testsrc=duration=60:size=${WIDTH}x${HEIGHT}:rate=30 \\"
    echo "         -pix_fmt yuyv422 -f rawvideo ${VIDEO_SRC}"
    exit 1
fi

echo "==> 步骤 5：把视频喂给虚拟摄像头（这个进程会持续运行）"
echo "    保持本终端开着，另开一个终端运行采集程序。"
echo "    停止时按 Ctrl+C。"
echo ""
echo "喂流命令："
echo "  ffmpeg -re -f rawvideo -pixel_format yuyv422 -video_size ${WIDTH}x${HEIGHT} \\"
echo "         -stream_loop -1 -i $VIDEO_SRC -pix_fmt yuyv422 -f v4l2 $DEV"
echo ""
echo "另开终端运行采集："
echo "  ./build/capture_frame $DEV $WIDTH $HEIGHT frame.yuv"
