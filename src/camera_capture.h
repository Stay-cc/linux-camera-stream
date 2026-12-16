#ifndef CAMERA_CAPTURE_H
#define CAMERA_CAPTURE_H

#include <string>
#include <vector>
#include <cstdint>

// V4L2 采集封装类
// 职责：打开摄像头设备、配置采集格式、mmap 内存映射、抓取帧、释放资源
// 这是整个项目的采集层，后续会接入多线程流水线（第 2 周）
class CameraCapture {
public:
    CameraCapture();
    ~CameraCapture();

    // 打开设备并完成初始化
    // dev: 设备路径，例如 "/dev/video0"
    // width/height: 期望分辨率
    // 返回 true 表示成功
    bool open(const std::string& dev, int width, int height);

    // 抓取一帧，数据写入 out（长度由 frameSize() 决定）
    // 返回 true 表示成功拿到一帧
    bool grabFrame(std::vector<uint8_t>& out);

    // 当前帧的字节大小
    size_t frameSize() const { return m_frameSize; }

    // 当前像素格式（V4L2 四字符码，如 'YUYV'）
    uint32_t pixelFormat() const { return m_pixelFormat; }

    // 释放所有资源
    void close();

    // 是否已打开
    bool isOpen() const { return m_fd >= 0; }

private:
    // V4L2 ioctl 封装
    int xioctl(int fd, unsigned long request, void* arg);

    // 初始化 mmap 缓冲区
    bool initMmap();
    // 开始采集流
    bool startCapture();
    // 停止采集流
    void stopCapture();

    int m_fd = -1;                       // 设备文件描述符
    uint32_t m_pixelFormat = 0;          // 当前像素格式
    size_t m_frameSize = 0;              // 每帧字节数
    std::vector<void*> m_buffers;        // mmap 映射的缓冲区起始地址
    std::vector<size_t> m_bufferLengths; // 每个缓冲区的长度
    bool m_capturing = false;
};

#endif // CAMERA_CAPTURE_H
