#include <atomic>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <string>
#include <thread>
#include <chrono>

#include "service/camera_service.h"
#include "service/control_server.h"

namespace {

volatile std::sig_atomic_t g_stopRequested = 0;

void handleSignal(int) {
    g_stopRequested = 1;
}

void printUsage(const char* program) {
    std::cerr << "用法: " << program << " [options]\n"
              << "  --port <port>        控制端口（默认 9000）\n"
              << "  --dev <device>       摄像头设备（默认 /dev/video0）\n"
              << "  --width <w>          默认宽度（默认 640）\n"
              << "  --height <h>         默认高度（默认 480）\n"
              << "  --fps <fps>          默认帧率（默认 25）\n"
              << "  --kbps <kbps>        默认码率 kbps（默认 1000）\n"
              << "  --ring <frames>      帧队列容量（默认 8；spsc 会向上取整为 2 的幂）\n"
              << "  --queue <mode>       帧队列类型：spsc（默认，无锁）或 locked（互斥锁）\n"
              << "  --rtsp <url>         默认外部 RTSP 推流地址（设置后优先于内置 RTSP 服务）\n"
              << "  --rtsp-port <port>   内置 RTSP 服务端口（默认 8554；0 表示关闭）\n"
              << "  --rtsp-host <host>   返回给客户端的 RTSP 主机名/IP（默认 127.0.0.1）\n"
              << "  --out <file.h264>    默认本地输出文件（可选）\n"
              << "  --auto-start         启动后自动开始推流（等价于自动调用 STREAM_START）\n"
              << "  --model <name>       设备型号\n"
              << "  --firmware <ver>     固件版本\n"
              << "  --serial <sn>        序列号\n"
              << "  --help               显示帮助\n";
}

} // namespace

int main(int argc, char** argv) {
    lcsp::StreamConfig config;
    lcsp::DeviceInfo device;
    uint16_t port = lcsp::kDefaultControlPort;
    int bitrateKbps = config.bitrate / 1000;
    bool autoStart = false;

    try {
        for (int i = 1; i < argc; ++i) {
            const std::string arg = argv[i];
            if (arg == "--help" || arg == "-h") {
                printUsage(argv[0]);
                return 0;
            }
            // 无值开关放在“缺少参数值”检查之前
            if (arg == "--auto-start") {
                autoStart = true;
                continue;
            }
            if (i + 1 >= argc) {
                std::cerr << "缺少参数值: " << arg << std::endl;
                printUsage(argv[0]);
                return 1;
            }
            const std::string value = argv[++i];
            if (arg == "--port") {
                int p = std::stoi(value);
                if (p < 0 || p > 65535) {
                    std::cerr << "端口非法: " << value << std::endl;
                    return 1;
                }
                port = static_cast<uint16_t>(p);
            } else if (arg == "--dev") {
                config.dev = value;
            } else if (arg == "--width") {
                config.width = std::stoi(value);
            } else if (arg == "--height") {
                config.height = std::stoi(value);
            } else if (arg == "--fps") {
                config.fps = std::stoi(value);
            } else if (arg == "--kbps") {
                bitrateKbps = std::stoi(value);
            } else if (arg == "--ring") {
                int ring = std::stoi(value);
                if (ring <= 0) {
                    std::cerr << "--ring 必须大于 0" << std::endl;
                    return 1;
                }
                config.ringCapacity = static_cast<size_t>(ring);
            } else if (arg == "--queue") {
                if (!parseQueueMode(value, config.queueMode)) {
                    std::cerr << "--queue 只支持 spsc 或 locked: " << value << std::endl;
                    return 1;
                }
            } else if (arg == "--rtsp") {
                config.rtspUrl = value;
            } else if (arg == "--rtsp-port") {
                int p = std::stoi(value);
                if (p < 0 || p > 65535) {
                    std::cerr << "--rtsp-port 非法: " << value << std::endl;
                    return 1;
                }
                config.rtspPort = p;
            } else if (arg == "--rtsp-host") {
                config.rtspHost = value;
            } else if (arg == "--out") {
                config.outFile = value;
            } else if (arg == "--model") {
                device.model = value;
            } else if (arg == "--firmware") {
                device.firmware = value;
            } else if (arg == "--serial") {
                device.serial = value;
            } else {
                std::cerr << "未知参数: " << arg << std::endl;
                printUsage(argv[0]);
                return 1;
            }
        }
    } catch (const std::exception& e) {
        std::cerr << "参数解析失败: " << e.what() << std::endl;
        return 1;
    }

    if (bitrateKbps <= 0) {
        std::cerr << "--kbps 必须大于 0" << std::endl;
        return 1;
    }
    config.bitrate = bitrateKbps * 1000;

    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif

    lcsp::CameraService service(config, device);
    lcsp::ControlServer server(port, service);
    std::string error;
    if (!server.start(&error)) {
        std::cerr << "启动控制服务器失败: " << error << std::endl;
        return 1;
    }

    std::cout << "[lcspd] control server listening on 0.0.0.0:" << server.port()
              << " (device=" << config.dev
              << " " << config.width << "x" << config.height
              << " @" << config.fps << "fps, " << bitrateKbps << " kbps"
              << ", queue=" << queueModeName(config.queueMode)
              << ", ring=" << config.ringCapacity << ")"
              << std::endl;
    if (!config.rtspUrl.empty()) {
        std::cout << "[lcspd] default external rtsp url: " << config.rtspUrl << std::endl;
    } else if (config.rtspPort > 0) {
        std::cout << "[lcspd] internal RTSP server will listen on port "
                  << config.rtspPort << " (url host " << config.rtspHost << ")"
                  << std::endl;
    }
    if (!config.outFile.empty()) {
        std::cout << "[lcspd] default out file: " << config.outFile << std::endl;
    }
    std::cout << "[lcspd] running, press Ctrl+C to stop" << std::endl;

    // 无人值守启动（systemd）：不依赖客户端，直接发一次 STREAM_START
    if (autoStart) {
        lcsp::Frame req;
        req.header.version = lcsp::kProtocolVersion;
        req.header.type = lcsp::MessageType::Request;
        req.header.code = lcsp::MessageCode::StreamStart;
        req.header.status = 0;
        req.header.seq = 1;
        req.header.payloadLen = 0;

        lcsp::Frame resp = service.handleRequest(req);
        if (resp.header.status == lcsp::toWire(lcsp::StatusCode::Ok)) {
            std::cout << "[lcspd] auto-start: stream started" << std::endl;
        } else {
            std::cout << "[lcspd] auto-start: STREAM_START failed, status=0x"
                      << std::hex << resp.header.status << std::dec
                      << " (camera may not be ready; run 'camera_cli stop' then 'start' later)"
                      << std::endl;
        }
    }

    while (!g_stopRequested) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "[lcspd] stopping..." << std::endl;
    server.stop();
    std::cout << "[lcspd] stopped" << std::endl;
    return 0;
}
