#include "capture_pipeline.h"

#include <iostream>
#include <chrono>
#include <vector>
#include <cstdint>

CapturePipeline::CapturePipeline(const std::string& dev, int width, int height,
                                 size_t bufferCapacity, const std::string& outFile,
                                 const std::string& rtspUrl, int fps, int bitrate)
    : m_ring(bufferCapacity),
      m_dev(dev), m_outFile(outFile), m_rtspUrl(rtspUrl),
      m_width(width), m_height(height),
      m_fpsParam(fps), m_bitrate(bitrate) {}

CapturePipeline::~CapturePipeline() {
    stop();
    join();
}

bool CapturePipeline::start() {
    if (m_started) return true;

    // 1. 打开摄像头（在启动线程前做，失败能立刻反馈）
    if (!m_camera.open(m_dev, m_width, m_height)) {
        std::cerr << "[Pipeline] 摄像头初始化失败" << std::endl;
        return false;
    }

    // 2. 初始化 H.264 编码器
    if (!m_encoder.init(m_width, m_height, m_fpsParam, m_bitrate)) {
        std::cerr << "[Pipeline] 编码器初始化失败" << std::endl;
        return false;
    }

    // 3. 打开输出文件（可选）
    if (!m_outFile.empty()) {
        m_outStream.open(m_outFile, std::ios::binary);
        if (!m_outStream) {
            std::cerr << "[Pipeline] 无法打开输出文件: " << m_outFile << std::endl;
            return false;
        }
    }

    // 4. 初始化 RTSP 推流（可选）
    if (!m_rtspUrl.empty()) {
        if (!m_pusher.init(m_rtspUrl, m_width, m_height, m_fpsParam,
                           m_encoder.codecContext())) {
            std::cerr << "[Pipeline] RTSP 推流初始化失败" << std::endl;
            return false;
        }
    }

    m_running = true;
    m_started = true;

    // 5. 启动采集线程（生产者）和处理线程（消费者）
    m_captureThread = std::thread(&CapturePipeline::captureLoop, this);
    m_processThread = std::thread(&CapturePipeline::processLoop, this);
    return true;
}

void CapturePipeline::stop() {
    m_running = false; // 设置退出标志，让两个循环体结束
}

void CapturePipeline::join() {
    if (m_captureThread.joinable()) m_captureThread.join();
    if (m_processThread.joinable()) m_processThread.join();
    if (m_outStream.is_open()) m_outStream.close();
    m_pusher.close();
}

// 采集线程：持续抓帧，塞进环形缓冲区
void CapturePipeline::captureLoop() {
    while (m_running) {
        std::vector<uint8_t> frame;
        if (m_camera.grabFrame(frame)) {
            m_totalFrames.fetch_add(1);
            // 推入环形缓冲区；缓冲区满时会阻塞，直到消费者腾出空位
            m_ring.push(std::move(frame));
        } else {
            // 抓帧失败（超时/出错），短暂让出 CPU，避免空转
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

// 处理线程：取帧 -> H.264 编码 -> 写文件 / RTSP 推流，同时统计帧率
void CapturePipeline::processLoop() {
    uint64_t lastCount = 0;
    auto lastTime = std::chrono::steady_clock::now();

    while (m_running) {
        // 阻塞等待一帧数据（缓冲区空时等待）
        std::vector<uint8_t> frame = m_ring.pop();

        // 编码这一帧 YUYV 数据，得到 H.264 裸流
        std::vector<uint8_t> encoded;
        if (!m_encoder.encode(frame.data(), static_cast<int>(frame.size()), encoded)) {
            continue;
        }

        if (encoded.empty()) {
            // 某些帧（如 B 帧延迟）可能暂未产出数据，跳过
            continue;
        }

        // 写文件（可选）
        if (m_outStream.is_open()) {
            m_outStream.write(reinterpret_cast<const char*>(encoded.data()),
                              encoded.size());
        }
        // RTSP 推流（可选）
        if (m_pusher.isOpen()) {
            m_pusher.writePacket(encoded.data(), static_cast<int>(encoded.size()));
        }

        // 每秒打印一次帧率
        uint64_t nowCount = m_totalFrames.load();
        auto nowTime = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(nowTime - lastTime).count();
        if (elapsed >= 1.0) {
            m_fps = (nowCount - lastCount) / elapsed;
            std::cout << "[Pipeline] 累计帧数=" << nowCount
                      << "  实时帧率=" << m_fps << " fps" << std::endl;
            lastCount = nowCount;
            lastTime = nowTime;
        }
    }

    // 退出前冲刷编码器缓冲，确保尾部数据不丢失
    std::vector<uint8_t> tail;
    if (m_encoder.flush(tail) && !tail.empty()) {
        if (m_outStream.is_open()) {
            m_outStream.write(reinterpret_cast<const char*>(tail.data()), tail.size());
        }
        if (m_pusher.isOpen()) {
            m_pusher.writePacket(tail.data(), static_cast<int>(tail.size()));
        }
    }
}
