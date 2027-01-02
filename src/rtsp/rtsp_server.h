#ifndef LCSP_RTSP_SERVER_H
#define LCSP_RTSP_SERVER_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <string>
#include <thread>
#include <vector>

#include "rtsp/rtp_packetizer.h"

namespace lcsp {

// 最小 RTSP 服务端（M4）：
//   - 支持 OPTIONS / DESCRIBE / SETUP / PLAY / PAUSE / TEARDOWN / GET_PARAMETER；
//   - UDP 单播 RTP 传输（H.264，payload type 96，90kHz 时间戳）；
//   - 接收 CapturePipeline 编码后的 H.264 Annex-B 数据，经 RtpPacketizer 打包后
//     发给处于 PLAY 状态的客户端；
//   - SDP 中携带从码流提取的 SPS/PPS（sprop-parameter-sets）。
class RtspServer {
public:
    explicit RtspServer(uint16_t port = 8554);
    ~RtspServer();

    bool start(std::string* error = nullptr);
    void stop();

    uint16_t port() const { return m_boundPort; }

    // 启动前设置编码帧率（用于 90kHz RTP 时间戳）
    void setFrameRate(int fps);
    // 由编码线程调用：送入一包 H.264 Annex-B 编码数据
    void onEncodedData(const uint8_t* data, size_t size, uint32_t frameIndex);

private:
    struct Session {
        std::mutex mtx;
        int rtpFd = -1;
        struct sockaddr_in clientAddr;
        uint16_t clientRtpPort = 0;
        uint16_t serverRtpPort = 0;
        std::string id;
        bool playing = false;
        // 最近活跃时间：收到该会话 RTSP 请求（含保活）或成功发送 RTP 时刷新
        std::chrono::steady_clock::time_point lastActivity;
    };

    struct ControlConn {
        explicit ControlConn(int f) : fd(f) {}
        std::mutex mtx;
        int fd;
        bool closed = false;
    };

    void acceptLoop();
    void handleClient(std::shared_ptr<ControlConn> conn, struct sockaddr_in peer);
    bool sendRaw(ControlConn& conn, const std::string& data);
    void cleanupSession(const std::shared_ptr<Session>& session);
    bool buildSdp(int timeoutMs, std::string& sdp);
    static void closeConn(ControlConn& conn);

    uint16_t m_requestedPort;
    uint16_t m_boundPort = 0;
    int m_listenFd = -1;
    std::atomic<bool> m_running;
    int m_fps;
    uint32_t m_nextSessionId;
    // 会话超时时间与客户端上限（默认 60s / 16 个，可用环境变量覆盖便于测试）
    int m_sessionTimeoutSec;
    size_t m_maxSessions;

    RtpPacketizer m_packetizer;

    std::thread m_acceptThread;
    std::mutex m_controlsMutex;
    std::vector<std::shared_ptr<ControlConn>> m_controls;
    std::vector<std::thread> m_clientThreads;

    std::mutex m_sessionsMutex;
    std::vector<std::shared_ptr<Session>> m_sessions;

    std::mutex m_paramMutex;
    std::condition_variable m_paramCv;
    std::vector<uint8_t> m_sps;
    std::vector<uint8_t> m_pps;
};

} // namespace lcsp

#endif // LCSP_RTSP_SERVER_H
