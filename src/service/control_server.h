#ifndef LCSP_CONTROL_SERVER_H
#define LCSP_CONTROL_SERVER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lcsp {

class CameraService;
struct Frame;

// LCSP/1 TCP 控制面服务器（M2 最小实现）：
//   - 监听 TCP 端口，每连接一个读线程；
//   - 用 FrameStreamDecoder 处理粘包/拆包/CRC 校验；
//   - 把 REQUEST 交给 CameraService，回 RESPONSE；
//   - M2 暂未广播 EVENT（M3 接入）。
class ControlServer {
public:
    ControlServer(uint16_t port, CameraService& service);
    ~ControlServer();

    // 绑定端口并启动 accept 线程；失败时返回 false 并填充 error。
    bool start(std::string* error = nullptr);
    // 停止 accept、关闭客户端连接并等待所有线程退出。
    void stop();

    uint16_t port() const { return m_boundPort; }
    bool isRunning() const { return m_running.load(); }

private:
    struct ClientConn {
        explicit ClientConn(int f) : fd(f) {}
        std::mutex mtx;
        int fd;
        bool closed = false;
        uint32_t nextEventSeq = 1;
        std::deque<std::vector<uint8_t>> outQueue;
    };

    void acceptLoop();
    void handleClient(std::shared_ptr<ClientConn> conn);
    bool sendAll(ClientConn& conn, const uint8_t* data, size_t len);
    bool flushEvents(ClientConn& conn);
    void broadcastEvent(const Frame& event);
    void statsLoop();
    static void closeConn(ClientConn& conn);

    uint16_t m_requestedPort;
    uint16_t m_boundPort = 0;
    int m_listenFd = -1;
    CameraService& m_service;
    std::atomic<bool> m_running{false};

    std::thread m_acceptThread;
    std::thread m_statsThread;
    std::mutex m_clientsMutex;
    std::vector<std::shared_ptr<ClientConn>> m_clients;
    std::vector<std::thread> m_clientThreads;
};

} // namespace lcsp

#endif // LCSP_CONTROL_SERVER_H
