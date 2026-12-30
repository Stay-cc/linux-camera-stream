#include "capture_pipeline.h"

#include <iostream>
#include <csignal>
#include <string>
#include <chrono>
#include <thread>
#include <atomic>

// 全局流水线指针 + 停止标志，供信号处理函数调用 stop()
static CapturePipeline* g_pipeline = nullptr;
static std::atomic<bool> g_stopRequested{false};

// 信号处理：Ctrl+C 时优雅退出
static void signalHandler(int) {
    g_stopRequested = true;
    if (g_pipeline) {
        g_pipeline->stop();
    }
}

// 第 4 周里程碑：连续采集 + H.264 编码 + RTSP 推流（收官）
// 用法：
//   ./capture_stream /dev/video0 640 480 <输出文件.h264|-> <rtsp地址|-> [帧队列容量] [码率kbps] [队列类型:spsc|locked]
//   - 输出文件传 "-" 表示不写文件
//   - rtsp 地址传 "-" 表示不推流
//   - 队列类型默认 spsc（无锁）；传 locked 可切回互斥锁版本做对比
// 示例（只写文件）：
//   ./capture_stream /dev/video0 640 480 output.h264 - 8 1000
// 示例（只推流）：
//   ./capture_stream /dev/video0 640 480 - rtsp://127.0.0.1:8554/live 8 1000
// 示例（加锁队列对比）：
//   ./capture_stream /dev/video0 640 480 output.h264 - 8 1000 locked

int main(int argc, char** argv) {
    if (argc < 6) {
        std::cerr << "用法: " << argv[0]
                  << " <设备> <宽> <高> <输出文件.h264|-> <rtsp地址|->"
                  << " [帧队列容量(帧)] [码率(kbps)] [队列类型:spsc|locked]"
                  << std::endl;
        std::cerr << "示例(只写文件): " << argv[0]
                  << " /dev/video0 640 480 output.h264 - 8 1000" << std::endl;
        std::cerr << "示例(只推流):   " << argv[0]
                  << " /dev/video0 640 480 - rtsp://127.0.0.1:8554/live 8 1000" << std::endl;
        std::cerr << "示例(加锁队列): " << argv[0]
                  << " /dev/video0 640 480 output.h264 - 8 1000 locked" << std::endl;
        return 1;
    }

    std::string dev = argv[1];
    int width = std::stoi(argv[2]);
    int height = std::stoi(argv[3]);
    std::string outFile = (std::string(argv[4]) == "-") ? "" : argv[4];
    std::string rtspUrl = (std::string(argv[5]) == "-") ? "" : argv[5];
    // 帧队列容量，默认 8 帧
    size_t capacity = (argc >= 7) ? std::stoul(argv[6]) : 8;
    // 编码帧率，默认 25fps（和虚拟摄像头源一致）
    int fps = 25;
    // 码率，默认 1000 kbps
    int bitrateKbps = (argc >= 8) ? std::stoi(argv[7]) : 1000;

    // 队列类型：默认 spsc（无锁），可选 locked（互斥锁+条件变量）
    QueueMode queueMode = QueueMode::Spsc;
    if (argc >= 9) {
        if (!parseQueueMode(argv[8], queueMode)) {
            std::cerr << "队列类型只支持 spsc 或 locked: " << argv[8] << std::endl;
            return 1;
        }
    }

    // 注册 Ctrl+C 信号处理
    std::signal(SIGINT, signalHandler);

    CapturePipeline pipeline(dev, width, height, capacity, outFile, rtspUrl,
                             fps, bitrateKbps * 1000, queueMode);
    g_pipeline = &pipeline;

    std::cout << "开始连续采集 + H.264 编码";
    if (!outFile.empty()) std::cout << " + 写文件(" << outFile << ")";
    if (!rtspUrl.empty()) std::cout << " + RTSP推流(" << rtspUrl << ")";
    std::cout << " + 队列(" << queueModeName(queueMode) << ")";
    std::cout << "（按 Ctrl+C 退出）..." << std::endl;

    if (!pipeline.start()) {
        std::cerr << "启动失败" << std::endl;
        return 1;
    }

    // 主线程等待，直到收到停止信号
    while (!g_stopRequested) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    // 停止并等待线程结束
    pipeline.stop();
    pipeline.join();

    std::cout << "采集结束，共采集 " << pipeline.totalFrames() << " 帧" << std::endl;
    return 0;
}
