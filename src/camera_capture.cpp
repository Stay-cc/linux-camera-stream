#include "camera_capture.h"

#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <linux/videodev2.h>
#include <cstring>
#include <cerrno>
#include <stdexcept>
#include <iostream>

CameraCapture::CameraCapture() = default;

CameraCapture::~CameraCapture() {
    close();
}

int CameraCapture::xioctl(int fd, unsigned long request, void* arg) {
    int r;
    // V4L2 的 ioctl 有时会因 EINTR 被中断，需要重试
    do {
        r = ioctl(fd, request, arg);
    } while (r == -1 && errno == EINTR);
    return r;
}

bool CameraCapture::open(const std::string& dev, int width, int height) {
    close(); // 先清理旧状态

    m_fd = ::open(dev.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (m_fd < 0) {
        std::cerr << "[CameraCapture] 打开设备失败: " << dev
                  << " (" << strerror(errno) << ")" << std::endl;
        return false;
    }

    // 1. 查询设备能力，确认支持视频采集
    v4l2_capability cap;
    if (xioctl(m_fd, VIDIOC_QUERYCAP, &cap) == -1) {
        std::cerr << "[CameraCapture] VIDIOC_QUERYCAP 失败" << std::endl;
        close();
        return false;
    }
    if (!(cap.capabilities & V4L2_CAP_VIDEO_CAPTURE)) {
        std::cerr << "[CameraCapture] 设备不支持视频采集" << std::endl;
        close();
        return false;
    }
    if (!(cap.capabilities & V4L2_CAP_STREAMING)) {
        std::cerr << "[CameraCapture] 设备不支持流式 I/O（mmap）" << std::endl;
        close();
        return false;
    }

    // 2. 设置采集格式：优先 YUYV（YUV 4:2:2），这是最标准的原始格式
    v4l2_format fmt;
    memset(&fmt, 0, sizeof(fmt));
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = width;
    fmt.fmt.pix.height = height;
    fmt.fmt.pix.pixelformat = V4L2_PIX_FMT_YUYV;
    fmt.fmt.pix.field = V4L2_FIELD_NONE;

    if (xioctl(m_fd, VIDIOC_S_FMT, &fmt) == -1) {
        std::cerr << "[CameraCapture] VIDIOC_S_FMT(YUYV) 失败: "
                  << strerror(errno) << std::endl;
        std::cerr << "[CameraCapture] 提示：设备可能不支持 YUYV，可改用 MJPEG"
                  << std::endl;
        close();
        return false;
    }

    // 记录设备实际协商出的格式和大小（驱动可能调整了分辨率）
    m_pixelFormat = fmt.fmt.pix.pixelformat;
    int actualWidth = fmt.fmt.pix.width;
    int actualHeight = fmt.fmt.pix.height;
    m_frameSize = fmt.fmt.pix.sizeimage;
    if (m_frameSize == 0) {
        // 有些驱动不填 sizeimage，手动按 YUYV 2 字节/像素估算
        m_frameSize = actualWidth * actualHeight * 2;
    }

    char fourcc[5] = {0};
    fourcc[0] = (m_pixelFormat >> 0) & 0xFF;
    fourcc[1] = (m_pixelFormat >> 8) & 0xFF;
    fourcc[2] = (m_pixelFormat >> 16) & 0xFF;
    fourcc[3] = (m_pixelFormat >> 24) & 0xFF;
    std::cout << "[CameraCapture] 格式=" << fourcc
              << " 分辨率=" << actualWidth << "x" << actualHeight
              << " 帧大小=" << m_frameSize << " 字节" << std::endl;

    if (!initMmap()) {
        close();
        return false;
    }
    if (!startCapture()) {
        close();
        return false;
    }
    return true;
}

bool CameraCapture::initMmap() {
    // 3. 申请缓冲区（4 个，双缓冲/多缓冲避免丢帧）
    v4l2_requestbuffers req;
    memset(&req, 0, sizeof(req));
    req.count = 4;
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;

    if (xioctl(m_fd, VIDIOC_REQBUFS, &req) == -1) {
        std::cerr << "[CameraCapture] VIDIOC_REQBUFS 失败" << std::endl;
        return false;
    }
    if (req.count < 2) {
        std::cerr << "[CameraCapture] 缓冲区数量不足" << std::endl;
        return false;
    }

    m_buffers.resize(req.count);
    m_bufferLengths.resize(req.count);

    // 4. 查询每个缓冲区的信息并 mmap 到用户空间
    for (unsigned int i = 0; i < req.count; ++i) {
        v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;

        if (xioctl(m_fd, VIDIOC_QUERYBUF, &buf) == -1) {
            std::cerr << "[CameraCapture] VIDIOC_QUERYBUF 失败" << std::endl;
            return false;
        }

        m_bufferLengths[i] = buf.length;
        m_buffers[i] = mmap(nullptr, buf.length,
                            PROT_READ | PROT_WRITE, MAP_SHARED, m_fd, buf.m.offset);
        if (m_buffers[i] == MAP_FAILED) {
            std::cerr << "[CameraCapture] mmap 失败" << std::endl;
            return false;
        }
    }
    return true;
}

bool CameraCapture::startCapture() {
    // 5. 把所有缓冲区入队
    for (unsigned int i = 0; i < m_buffers.size(); ++i) {
        v4l2_buffer buf;
        memset(&buf, 0, sizeof(buf));
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = i;
        if (xioctl(m_fd, VIDIOC_QBUF, &buf) == -1) {
            std::cerr << "[CameraCapture] VIDIOC_QBUF 失败" << std::endl;
            return false;
        }
    }

    // 6. 开始采集流
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (xioctl(m_fd, VIDIOC_STREAMON, &type) == -1) {
        std::cerr << "[CameraCapture] VIDIOC_STREAMON 失败" << std::endl;
        return false;
    }
    m_capturing = true;
    return true;
}

void CameraCapture::stopCapture() {
    if (m_capturing) {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        xioctl(m_fd, VIDIOC_STREAMOFF, &type);
        m_capturing = false;
    }
}

bool CameraCapture::grabFrame(std::vector<uint8_t>& out) {
    if (!isOpen() || !m_capturing) {
        return false;
    }

    // 7. 从驱动出队一帧（O_NONBLOCK 模式下用 select 等待可读）
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(m_fd, &fds);
    timeval tv{2, 0}; // 超时 2 秒
    int r = select(m_fd + 1, &fds, nullptr, nullptr, &tv);
    if (r <= 0) {
        return false; // 超时或出错
    }

    v4l2_buffer buf;
    memset(&buf, 0, sizeof(buf));
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;

    if (xioctl(m_fd, VIDIOC_DQBUF, &buf) == -1) {
        return false;
    }

    // 8. 拷贝出这一帧数据
    out.assign(static_cast<uint8_t*>(m_buffers[buf.index]),
               static_cast<uint8_t*>(m_buffers[buf.index]) + buf.bytesused);

    // 9. 把缓冲区重新入队，循环使用
    if (xioctl(m_fd, VIDIOC_QBUF, &buf) == -1) {
        std::cerr << "[CameraCapture] VIDIOC_QBUF 失败" << std::endl;
        return false;
    }
    return true;
}

void CameraCapture::close() {
    stopCapture();

    // 释放 mmap（记录长度逐个 munmap）
    for (size_t i = 0; i < m_buffers.size(); ++i) {
        if (m_buffers[i] && m_buffers[i] != MAP_FAILED) {
            munmap(m_buffers[i], m_bufferLengths[i]);
        }
    }
    m_buffers.clear();
    m_bufferLengths.clear();

    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    m_frameSize = 0;
    m_pixelFormat = 0;
}
