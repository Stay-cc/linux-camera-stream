#ifndef LCSP_CAMERA_CLIENT_H
#define LCSP_CAMERA_CLIENT_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "protocol/protocol.h"

namespace lcsp {

// LCSP/1 TCP 客户端库（供 CLI / Qt UI 共用）：
//   - 后台接收线程处理粘包、拆包、seq 匹配与 EVENT 分发；
//   - request() 同步等待对应 seq 的 RESPONSE（带超时）；
//   - 断线时让所有 pending 请求立即失败返回，不永久阻塞调用方。
class CameraClient {
public:
    CameraClient(const std::string& host, uint16_t port);
    ~CameraClient();

    bool connect(std::string* error = nullptr);
    void close();
    bool isConnected() const { return m_connected.load(); }

    // 发送 REQUEST 并等待 RESPONSE。返回 false 表示传输/超时/连接错误；
    // 成功收到 RESPONSE 时返回 true（业务错误看 response.header.status）。
    bool request(MessageCode code, const std::vector<uint8_t>& payload,
                 Frame& response, int timeoutMs = 2000,
                 std::string* error = nullptr);

    // EVENT 回调（在接收线程中调用，UI 层需自行投递回 UI 线程）
    void setEventCallback(const std::function<void(const Frame&)>& callback);

private:
    struct Pending {
        bool done = false;
        bool ok = false;
        Frame response;
        std::string error;
    };

    void readerLoop();
    void failAllPending(const std::string& reason);
    bool sendBytesLocked(const uint8_t* data, size_t len);

    std::string m_host;
    uint16_t m_port;
    int m_fd = -1;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_connected{false};
    std::atomic<uint32_t> m_nextSeq{1};
    std::thread m_readerThread;

    std::mutex m_sendMutex;

    std::mutex m_pendingMutex;
    std::condition_variable m_pendingCv;
    std::map<uint32_t, std::shared_ptr<Pending>> m_pending;

    std::mutex m_eventMutex;
    std::function<void(const Frame&)> m_eventCallback;
};

} // namespace lcsp

#endif // LCSP_CAMERA_CLIENT_H
