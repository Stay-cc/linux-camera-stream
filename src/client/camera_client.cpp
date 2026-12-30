#include "client/camera_client.h"

#include <cerrno>
#include <chrono>
#include <cstring>
#include <exception>
#include <iostream>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include "protocol/frame_codec.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace lcsp {

CameraClient::CameraClient(const std::string& host, uint16_t port)
    : m_host(host), m_port(port) {}

CameraClient::~CameraClient() {
    close();
}

bool CameraClient::connect(std::string* error) {
    close();

    struct addrinfo hints;
    std::memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;

    const std::string portStr = std::to_string(m_port);
    struct addrinfo* result = nullptr;
    int rc = ::getaddrinfo(m_host.c_str(), portStr.c_str(), &hints, &result);
    if (rc != 0) {
        if (error) *error = std::string("getaddrinfo failed: ") + gai_strerror(rc);
        return false;
    }

    int fd = -1;
    int lastErrno = 0;
    for (struct addrinfo* ai = result; ai != nullptr; ai = ai->ai_next) {
        fd = ::socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (fd < 0) {
            lastErrno = errno;
            continue;
        }
        if (::connect(fd, ai->ai_addr, ai->ai_addrlen) == 0) {
            break;
        }
        lastErrno = errno;
        ::close(fd);
        fd = -1;
    }
    ::freeaddrinfo(result);

    if (fd < 0) {
        if (error) {
            *error = std::string("connect failed: ") + std::strerror(lastErrno);
        }
        return false;
    }

    struct timeval rcvTimeout;
    rcvTimeout.tv_sec = 0;
    rcvTimeout.tv_usec = 200 * 1000;
    ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));

    struct timeval sndTimeout;
    sndTimeout.tv_sec = 1;
    sndTimeout.tv_usec = 0;
    ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &sndTimeout, sizeof(sndTimeout));

    m_fd = fd;
    m_nextSeq.store(1);
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pending.clear();
    }
    m_running.store(true);
    m_connected.store(true);

    try {
        m_readerThread = std::thread(&CameraClient::readerLoop, this);
    } catch (const std::exception& e) {
        m_running.store(false);
        m_connected.store(false);
        ::close(m_fd);
        m_fd = -1;
        if (error) *error = std::string("failed to start reader thread: ") + e.what();
        return false;
    }
    return true;
}

void CameraClient::close() {
    m_connected.store(false);
    if (m_fd >= 0) {
        ::shutdown(m_fd, SHUT_RDWR);
    }
    if (m_running.exchange(false) && m_readerThread.joinable()) {
        m_readerThread.join();
    } else if (m_readerThread.joinable()) {
        m_readerThread.join();
    }
    if (m_fd >= 0) {
        ::close(m_fd);
        m_fd = -1;
    }
    failAllPending("connection closed");
}

void CameraClient::failAllPending(const std::string& reason) {
    std::lock_guard<std::mutex> lock(m_pendingMutex);
    for (std::map<uint32_t, std::shared_ptr<Pending>>::iterator it = m_pending.begin();
         it != m_pending.end(); ++it) {
        if (!it->second->done) {
            it->second->done = true;
            it->second->ok = false;
            it->second->error = reason;
        }
    }
    m_pending.clear();
    m_pendingCv.notify_all();
}

bool CameraClient::sendBytesLocked(const uint8_t* data, size_t len) {
    if (m_fd < 0 || !m_connected.load()) {
        return false;
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(m_fd, data + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return false;
        }
        if (n == 0) {
            return false;
        }
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool CameraClient::request(MessageCode code, const std::vector<uint8_t>& payload,
                           Frame& response, int timeoutMs, std::string* error) {
    if (!m_connected.load()) {
        if (error) *error = "not connected";
        return false;
    }

    uint32_t seq = m_nextSeq.fetch_add(1);
    if (seq == 0) {
        seq = m_nextSeq.fetch_add(1);
    }

    std::vector<uint8_t> wire;
    try {
        wire = encodeFrame(MessageType::Request, code, 0, seq, payload);
    } catch (const std::exception& e) {
        if (error) *error = std::string("encode request failed: ") + e.what();
        return false;
    }

    std::shared_ptr<Pending> pending(new Pending());
    {
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pending[seq] = pending;
    }

    bool sent = false;
    {
        std::lock_guard<std::mutex> lock(m_sendMutex);
        sent = sendBytesLocked(wire.data(), wire.size());
    }
    if (!sent) {
        m_connected.store(false);
        std::lock_guard<std::mutex> lock(m_pendingMutex);
        m_pending.erase(seq);
        if (error) *error = "send failed";
        return false;
    }

    {
        std::unique_lock<std::mutex> lock(m_pendingMutex);
        bool done = m_pendingCv.wait_for(
            lock, std::chrono::milliseconds(timeoutMs),
            [&pending] { return pending->done; });
        m_pending.erase(seq);
        if (!done) {
            if (error) *error = "request timeout";
            return false;
        }
    }

    if (!pending->ok) {
        if (error) *error = pending->error;
        return false;
    }
    response = pending->response;
    return true;
}

void CameraClient::readerLoop() {
    FrameStreamDecoder decoder;
    uint8_t buffer[4096];

    while (m_running.load()) {
        int fd = m_fd;
        if (fd < 0) {
            break;
        }
        ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n > 0) {
            decoder.append(buffer, static_cast<size_t>(n));
            for (;;) {
                Frame frame;
                std::string parseError;
                FrameStreamDecoder::Result result = decoder.next(frame, &parseError);
                if (result == FrameStreamDecoder::kNeedMore) {
                    break;
                }
                if (result == FrameStreamDecoder::kError) {
                    std::cerr << "[CameraClient] protocol error: " << parseError << std::endl;
                    m_connected.store(false);
                    failAllPending("protocol error");
                    return;
                }
                if (frame.header.type == MessageType::Response) {
                    std::shared_ptr<Pending> pending;
                    {
                        std::lock_guard<std::mutex> lock(m_pendingMutex);
                        std::map<uint32_t, std::shared_ptr<Pending>>::iterator it =
                            m_pending.find(frame.header.seq);
                        if (it != m_pending.end()) {
                            pending = it->second;
                            m_pending.erase(it);
                        }
                    }
                    if (pending) {
                        {
                            std::lock_guard<std::mutex> lock(m_pendingMutex);
                            pending->response = frame;
                            pending->ok = true;
                            pending->done = true;
                        }
                        m_pendingCv.notify_all();
                    }
                } else if (frame.header.type == MessageType::Event) {
                    std::function<void(const Frame&)> callback;
                    {
                        std::lock_guard<std::mutex> lock(m_eventMutex);
                        callback = m_eventCallback;
                    }
                    if (callback) {
                        callback(frame);
                    }
                }
            }
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            break;
        }
    }

    m_connected.store(false);
    failAllPending("connection closed");
}

void CameraClient::setEventCallback(const std::function<void(const Frame&)>& callback) {
    std::lock_guard<std::mutex> lock(m_eventMutex);
    m_eventCallback = callback;
}

} // namespace lcsp
