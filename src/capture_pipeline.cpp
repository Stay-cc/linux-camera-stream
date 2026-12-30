#include "capture_pipeline.h"

#include <cstdlib>
#include <iostream>
#include <chrono>
#include <vector>
#include <cstdint>

CapturePipeline::CapturePipeline(const std::string& dev, int width, int height,
                                 size_t bufferCapacity, const std::string& outFile,
                                 const std::string& rtspUrl, int fps, int bitrate,
                                 QueueMode queueMode)
    : m_queue(createFrameQueue(queueMode, bufferCapacity)),
      m_queueMode(queueMode),
      m_dev(dev), m_outFile(outFile), m_rtspUrl(rtspUrl),
      m_width(width), m_height(height),
      m_fpsParam(fps), m_bitrate(bitrate) {
    // 压测钩子：模拟慢编码（毫秒/帧），正常运行时该环境变量不设置
    const char* delay = std::getenv("LCSP_ENCODE_DELAY_MS");
    if (delay != nullptr) {
        int value = std::atoi(delay);
        if (value > 0) {
            m_simulatedEncodeDelayMs = value;
        }
    }
}

CapturePipeline::~CapturePipeline() {
    stop();
    join();
}

bool CapturePipeline::queryControl(uint32_t cid, ControlInfo& info, int* error) {
    return m_camera.queryControl(cid, info, error);
}

bool CapturePipeline::getControl(uint32_t cid, int32_t& value, int* error) {
    return m_camera.getControl(cid, value, error);
}

bool CapturePipeline::setControl(uint32_t cid, int32_t value, int32_t& effective, int* error) {
    return m_camera.setControl(cid, value, effective, error);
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

    std::cout << "[Pipeline] 帧队列=" << m_queue->name()
              << " 容量=" << m_queue->capacity() << " 帧"
              << " 策略="
              << (m_queueMode == QueueMode::Locked ? "满则阻塞(不丢帧)"
                                                    : "满则丢新帧(不阻塞采集)");
    if (m_simulatedEncodeDelayMs > 0) {
        std::cout << " [压测:模拟编码耗时 " << m_simulatedEncodeDelayMs << "ms/帧]";
    }
    std::cout << std::endl;

    m_running = true;
    m_started = true;

    // 5. 启动采集线程（生产者）和处理线程（消费者）
    m_captureThread = std::thread(&CapturePipeline::captureLoop, this);
    m_processThread = std::thread(&CapturePipeline::processLoop, this);
    return true;
}

void CapturePipeline::stop() {
    m_running = false; // 设置退出标志，让两个循环体结束
    if (m_queue) {
        m_queue->close(); // 唤醒可能阻塞在满/空等待上的采集/处理线程
    }
}

void CapturePipeline::join() {
    if (m_captureThread.joinable()) m_captureThread.join();
    if (m_processThread.joinable()) m_processThread.join();
    if (m_outStream.is_open()) m_outStream.close();
    m_pusher.close();
    m_encoder.close();
    m_camera.close();
    if (m_queue) {
        m_queue->close();
    }
    m_started = false;
}

// 采集线程：持续抓帧，塞进帧队列
void CapturePipeline::captureLoop() {
    while (m_running) {
        std::vector<uint8_t> frame;
        if (m_camera.grabFrame(frame)) {
            m_totalFrames.fetch_add(1);
            PushResult result = m_queue->push(std::move(frame));
            if (result == PushResult::Closed) {
                break; // 已停止
            }
            if (result == PushResult::Full) {
                // SPSC 非阻塞语义：队列满时丢弃刚采到的这帧，
                // 保证采集线程不被编码线程拖慢（locked 队列不会走到这里）
                m_queueDrops.fetch_add(1);
            }
        } else {
            if (!m_running) {
                break;
            }
            m_droppedFrames.fetch_add(1);
            // 抓帧失败（超时/出错），短暂让出 CPU，避免空转
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

// 处理线程：取帧 -> H.264 编码 -> 写文件 / RTSP 推流，同时统计帧率与编码耗时
void CapturePipeline::processLoop() {
    uint64_t lastProcessed = 0;
    uint32_t encodedFrameIndex = 0;
    std::chrono::nanoseconds encodeAccum(0);
    uint64_t encodeCount = 0;
    auto lastTime = std::chrono::steady_clock::now();

    while (m_running) {
        // 等待一帧数据（队列空时等待；stop() 会唤醒并返回 false）
        std::vector<uint8_t> frame;
        if (!m_queue->pop(frame)) {
            break;
        }

        // 压测钩子：模拟慢编码（仅当 LCSP_ENCODE_DELAY_MS 设置时生效）
        if (m_simulatedEncodeDelayMs > 0) {
            std::this_thread::sleep_for(
                std::chrono::milliseconds(m_simulatedEncodeDelayMs));
        }

        // 编码这一帧 YUYV 数据，得到 H.264 裸流
        std::vector<uint8_t> encoded;
        auto encodeStart = std::chrono::steady_clock::now();
        bool encodeOk = m_encoder.encode(frame.data(),
                                         static_cast<int>(frame.size()),
                                         encoded);
        auto encodeEnd = std::chrono::steady_clock::now();
        if (!encodeOk) {
            m_droppedFrames.fetch_add(1);
            continue;
        }
        encodeAccum += encodeEnd - encodeStart;
        ++encodeCount;

        if (encoded.empty()) {
            // 某些帧（如 B 帧延迟）可能暂未产出数据，跳过
            continue;
        }
        m_processedFrames.fetch_add(1);

        // 写文件（可选）
        if (m_outStream.is_open()) {
            m_outStream.write(reinterpret_cast<const char*>(encoded.data()),
                              encoded.size());
        }
        // RTSP 推流（可选）
        if (m_pusher.isOpen()) {
            m_pusher.writePacket(encoded.data(), static_cast<int>(encoded.size()));
        }
        // 编码数据回调（内置 RTSP/RTP 服务端模式）
        if (m_encodedCallback) {
            m_encodedCallback(encoded.data(), encoded.size(), encodedFrameIndex++);
        }

        // 每秒打印一次帧率与编码耗时
        uint64_t nowProcessed = m_processedFrames.load();
        auto nowTime = std::chrono::steady_clock::now();
        double elapsed = std::chrono::duration<double>(nowTime - lastTime).count();
        if (elapsed >= 1.0) {
            double currentFps = (nowProcessed - lastProcessed) / elapsed;
            m_fps.store(currentFps);
            unsigned long fpsX100 = static_cast<unsigned long>(currentFps * 100.0 + 0.5);
            if (fpsX100 > 65535ul) fpsX100 = 65535ul;
            m_fpsX100.store(static_cast<uint16_t>(fpsX100));

            double avgEncodeMs = 0.0;
            if (encodeCount > 0) {
                avgEncodeMs =
                    std::chrono::duration<double, std::milli>(encodeAccum).count() /
                    static_cast<double>(encodeCount);
            }
            m_encodeAvgMs.store(avgEncodeMs);
            encodeAccum = std::chrono::nanoseconds(0);
            encodeCount = 0;

            std::cout << "[Pipeline] 采集=" << m_totalFrames.load()
                      << " 已编码=" << nowProcessed
                      << " 帧率=" << currentFps << " fps"
                      << " 丢帧=" << droppedFrames()
                      << " 编码耗时=" << avgEncodeMs << " ms/帧" << std::endl;
            lastProcessed = nowProcessed;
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
