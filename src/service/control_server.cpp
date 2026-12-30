#include "service/control_server.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <exception>
#include <functional>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <utility>

#include "protocol/frame_codec.h"
#include "service/camera_service.h"

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace lcsp {

ControlServer::ControlServer(uint16_t port, CameraService& service)
    : m_requestedPort(port), m_service(service) {}

ControlServer::~ControlServer() {
    stop();
}

void ControlServer::closeConn(ClientConn& conn) {
    std::lock_guard<std::mutex> lock(conn.mtx);
    if (!conn.closed) {
        if (conn.fd >= 0) {
            ::close(conn.fd);
            conn.fd = -1;
        }
        conn.closed = true;
    }
}

bool ControlServer::sendAll(ClientConn& conn, const uint8_t* data, size_t len) {
    std::lock_guard<std::mutex> lock(conn.mtx);
    if (conn.closed || conn.fd < 0) {
        return false;
    }
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = ::send(conn.fd, data + sent, len - sent, MSG_NOSIGNAL);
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

bool ControlServer::flushEvents(ClientConn& conn) {
    for (;;) {
        std::vector<uint8_t> wire;
        {
            std::lock_guard<std::mutex> lock(conn.mtx);
            if (conn.closed || conn.fd < 0) {
                return false;
            }
            if (conn.outQueue.empty()) {
                return true;
            }
            wire.swap(conn.outQueue.front());
            conn.outQueue.pop_front();
        }
        if (!sendAll(conn, wire.data(), wire.size())) {
            return false;
        }
    }
}

void ControlServer::broadcastEvent(const Frame& event) {
    if (!m_running.load()) {
        return;
    }
    std::vector<std::shared_ptr<ClientConn>> conns;
    {
        std::lock_guard<std::mutex> lock(m_clientsMutex);
        conns = m_clients;
    }

    for (size_t i = 0; i < conns.size(); ++i) {
        std::shared_ptr<ClientConn> conn = conns[i];
        std::lock_guard<std::mutex> lock(conn->mtx);
        if (conn->closed || conn->fd < 0) {
            continue;
        }
        Frame out = event;
        out.header.version = kProtocolVersion;
        out.header.type = MessageType::Event;
        out.header.status = 0;
        uint32_t seq = conn->nextEventSeq++;
        if (seq == 0) {
            seq = conn->nextEventSeq++;
        }
        out.header.seq = seq;
        try {
            std::vector<uint8_t> wire = encodeFrame(out);
            if (conn->outQueue.size() >= 64) {
                conn->outQueue.pop_front(); // 有界队列：慢客户端丢弃最旧事件
            }
            conn->outQueue.push_back(std::move(wire));
        } catch (const std::exception& e) {
            std::cerr << "[ControlServer] encode event failed: " << e.what() << std::endl;
        }
    }
}

void ControlServer::statsLoop() {
    while (m_running.load()) {
        for (int i = 0; i < 10 && m_running.load(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        if (!m_running.load()) {
            break;
        }
        Frame event;
        if (m_service.buildStatsEvent(event)) {
            broadcastEvent(event);
        }
    }
}

bool ControlServer::start(std::string* error) {
    if (m_running.load()) {
        if (error) *error = "server is already running";
        return false;
    }

    // 避免客户端断开后 send 触发 SIGPIPE 杀死进程
#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket() failed: ") + std::strerror(errno);
        return false;
    }

    int yes = 1;
    if (::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes)) < 0) {
        if (error) *error = std::string("setsockopt(SO_REUSEADDR) failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }

    struct sockaddr_in addr;
    std::memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(m_requestedPort);

    if (::bind(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) < 0) {
        if (error) *error = std::string("bind() failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }

    if (::listen(fd, 16) < 0) {
        if (error) *error = std::string("listen() failed: ") + std::strerror(errno);
        ::close(fd);
        return false;
    }

    struct sockaddr_in bound;
    socklen_t boundLen = sizeof(bound);
    std::memset(&bound, 0, sizeof(bound));
    if (::getsockname(fd, reinterpret_cast<struct sockaddr*>(&bound), &boundLen) == 0) {
        m_boundPort = ntohs(bound.sin_port);
    } else {
        m_boundPort = m_requestedPort;
    }

    m_listenFd = fd;
    m_running.store(true);
    m_service.setEventCallback([this](const Frame& event) {
        broadcastEvent(event);
    });
    try {
        m_acceptThread = std::thread(&ControlServer::acceptLoop, this);
        m_statsThread = std::thread(&ControlServer::statsLoop, this);
    } catch (const std::exception& e) {
        m_running.store(false);
        if (m_acceptThread.joinable()) {
            m_acceptThread.join();
        }
        if (m_statsThread.joinable()) {
            m_statsThread.join();
        }
        m_service.setEventCallback(std::function<void(const Frame&)>());
        ::close(m_listenFd);
        m_listenFd = -1;
        if (error) *error = std::string("failed to start server threads: ") + e.what();
        return false;
    }
    return true;
}

void ControlServer::stop() {
    if (!m_running.exchange(false) && m_listenFd < 0 && !m_acceptThread.joinable()) {
        return;
    }

    if (m_acceptThread.joinable()) {
        m_acceptThread.join();
    }
    if (m_statsThread.joinable()) {
        m_statsThread.join();
    }

    std::vector<std::shared_ptr<ClientConn>> conns;
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(m_clientsMutex);
        conns = m_clients;
        threads.swap(m_clientThreads);
    }

    // shutdown 会唤醒阻塞在 recv/send 的客户端线程
    for (size_t i = 0; i < conns.size(); ++i) {
        std::lock_guard<std::mutex> lock(conns[i]->mtx);
        if (!conns[i]->closed && conns[i]->fd >= 0) {
            ::shutdown(conns[i]->fd, SHUT_RDWR);
        }
    }
    for (size_t i = 0; i < threads.size(); ++i) {
        if (threads[i].joinable()) {
            threads[i].join();
        }
    }

    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
    }
    {
        std::lock_guard<std::mutex> lock(m_clientsMutex);
        m_clients.clear();
    }
    m_service.setEventCallback(std::function<void(const Frame&)>());
}

void ControlServer::acceptLoop() {
    while (m_running.load()) {
        struct pollfd pfd;
        pfd.fd = m_listenFd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (pr == 0) {
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) {
                break;
            }
            continue;
        }

        int cfd = ::accept(m_listenFd, nullptr, nullptr);
        if (cfd < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (!m_running.load()) {
                break;
            }
            continue;
        }

        struct timeval rcvTimeout;
        rcvTimeout.tv_sec = 0;
        rcvTimeout.tv_usec = 100 * 1000;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));

        struct timeval sndTimeout;
        sndTimeout.tv_sec = 1;
        sndTimeout.tv_usec = 0;
        ::setsockopt(cfd, SOL_SOCKET, SO_SNDTIMEO, &sndTimeout, sizeof(sndTimeout));

        std::shared_ptr<ClientConn> conn(new ClientConn(cfd));
        bool started = false;
        {
            std::lock_guard<std::mutex> lock(m_clientsMutex);
            if (m_running.load()) {
                m_clients.push_back(conn);
                try {
                    m_clientThreads.emplace_back(&ControlServer::handleClient, this, conn);
                    started = true;
                } catch (...) {
                    m_clients.pop_back();
                }
            }
        }
        if (!started) {
            ::close(cfd);
        }
    }
}

void ControlServer::handleClient(std::shared_ptr<ClientConn> conn) {
    FrameStreamDecoder decoder;
    uint8_t buffer[4096];

    while (m_running.load()) {
        if (!flushEvents(*conn)) {
            closeConn(*conn);
            return;
        }

        int fd = -1;
        {
            std::lock_guard<std::mutex> lock(conn->mtx);
            if (conn->closed || conn->fd < 0) {
                break;
            }
            fd = conn->fd;
        }

        ssize_t n = ::recv(fd, buffer, sizeof(buffer), 0);
        if (n > 0) {
            decoder.append(buffer, static_cast<size_t>(n));
            for (;;) {
                Frame request;
                std::string error;
                FrameStreamDecoder::Result result = decoder.next(request, &error);
                if (result == FrameStreamDecoder::kNeedMore) {
                    break;
                }
                if (result == FrameStreamDecoder::kError) {
                    std::cerr << "[ControlServer] client protocol error: " << error << std::endl;
                    closeConn(*conn);
                    return;
                }
                if (request.header.type != MessageType::Request) {
                    std::cerr << "[ControlServer] unexpected non-REQUEST frame from client"
                              << std::endl;
                    closeConn(*conn);
                    return;
                }

                Frame response = m_service.handleRequest(request);
                std::vector<uint8_t> wire;
                try {
                    wire = encodeFrame(response);
                } catch (const std::exception& e) {
                    std::cerr << "[ControlServer] encode response failed: " << e.what()
                              << std::endl;
                    closeConn(*conn);
                    return;
                }
                if (!sendAll(*conn, wire.data(), wire.size())) {
                    closeConn(*conn);
                    return;
                }
            }
            if (!flushEvents(*conn)) {
                closeConn(*conn);
                return;
            }
        } else if (n == 0) {
            break;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                continue; // SO_RCVTIMEO 超时，回到循环检查 m_running 并 flush 事件
            }
            break;
        }
    }

    closeConn(*conn);
}

} // namespace lcsp
