#include "rtsp/rtsp_server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <iostream>
#include <map>
#include <poll.h>
#include <sstream>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif

namespace lcsp {

namespace {

// 会话与控制连接的默认超时（可用环境变量覆盖，便于测试）
const int kDefaultSessionTimeoutSec = 60;
const size_t kDefaultMaxSessions = 16;
const int kControlIdleTimeoutSec = 30;

int rtspEnvInt(const char* name, int fallback, int minValue, int maxValue) {
    const char* text = std::getenv(name);
    if (text == nullptr || *text == '\0') {
        return fallback;
    }
    char* end = nullptr;
    long value = std::strtol(text, &end, 10);
    if (end == text) {
        return fallback;
    }
    if (value < minValue) value = minValue;
    if (value > maxValue) value = maxValue;
    return static_cast<int>(value);
}

struct RtspRequest {
    std::string method;
    std::string url;
    std::string version;
    std::map<std::string, std::string> headers;
};

std::string toLower(const std::string& s) {
    std::string out = s;
    for (size_t i = 0; i < out.size(); ++i) {
        if (out[i] >= 'A' && out[i] <= 'Z') {
            out[i] = static_cast<char>(out[i] - 'A' + 'a');
        }
    }
    return out;
}

std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) {
        ++b;
    }
    size_t e = s.size();
    while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) {
        --e;
    }
    return s.substr(b, e - b);
}

bool parseRequest(const std::string& headerBlock, RtspRequest& req) {
    std::istringstream iss(headerBlock);
    std::string line;
    if (!std::getline(iss, line)) {
        return false;
    }
    if (!line.empty() && line[line.size() - 1] == '\r') {
        line.erase(line.size() - 1);
    }
    std::istringstream first(line);
    if (!(first >> req.method >> req.url >> req.version)) {
        return false;
    }

    while (std::getline(iss, line)) {
        if (!line.empty() && line[line.size() - 1] == '\r') {
            line.erase(line.size() - 1);
        }
        if (line.empty()) {
            continue;
        }
        size_t colon = line.find(':');
        if (colon == std::string::npos) {
            continue;
        }
        std::string key = toLower(trim(line.substr(0, colon)));
        std::string value = trim(line.substr(colon + 1));
        req.headers[key] = value;
    }
    return true;
}

std::string headerValue(const RtspRequest& req, const std::string& key) {
    std::map<std::string, std::string>::const_iterator it = req.headers.find(key);
    if (it == req.headers.end()) {
        return "";
    }
    return it->second;
}

std::string reasonPhrase(int code) {
    switch (code) {
        case 200: return "OK";
        case 400: return "Bad Request";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 454: return "Session Not Found";
        case 461: return "Unsupported Transport";
        case 500: return "Internal Server Error";
        case 503: return "Service Unavailable";
        default: return "Error";
    }
}

std::string makeResponse(int code, const std::string& cseq,
                         const std::vector<std::pair<std::string, std::string> >& headers,
                         const std::string& body) {
    std::ostringstream oss;
    oss << "RTSP/1.0 " << code << " " << reasonPhrase(code) << "\r\n";
    oss << "CSeq: " << (cseq.empty() ? "0" : cseq) << "\r\n";
    for (size_t i = 0; i < headers.size(); ++i) {
        oss << headers[i].first << ": " << headers[i].second << "\r\n";
    }
    if (!body.empty()) {
        oss << "Content-Length: " << body.size() << "\r\n";
    }
    oss << "\r\n";
    oss << body;
    return oss.str();
}

std::string base64Encode(const std::vector<uint8_t>& data) {
    static const char* table = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    size_t i = 0;
    while (i + 2 < data.size()) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8) |
                     static_cast<uint32_t>(data[i + 2]);
        out.push_back(table[(v >> 18) & 0x3F]);
        out.push_back(table[(v >> 12) & 0x3F]);
        out.push_back(table[(v >> 6) & 0x3F]);
        out.push_back(table[v & 0x3F]);
        i += 3;
    }
    if (i + 1 == data.size()) {
        uint32_t v = static_cast<uint32_t>(data[i]) << 16;
        out.push_back(table[(v >> 18) & 0x3F]);
        out.push_back(table[(v >> 12) & 0x3F]);
        out.push_back('=');
        out.push_back('=');
    } else if (i + 2 == data.size()) {
        uint32_t v = (static_cast<uint32_t>(data[i]) << 16) |
                     (static_cast<uint32_t>(data[i + 1]) << 8);
        out.push_back(table[(v >> 18) & 0x3F]);
        out.push_back(table[(v >> 12) & 0x3F]);
        out.push_back(table[(v >> 6) & 0x3F]);
        out.push_back('=');
    }
    return out;
}

bool parseClientPort(const std::string& transport, uint16_t& rtpPort) {
    std::string lower = toLower(transport);
    size_t pos = lower.find("client_port=");
    if (pos == std::string::npos) {
        return false;
    }
    pos += std::strlen("client_port=");
    // 允许 client_port=5000-5001 或 client_port=5000
    const char* start = transport.c_str() + pos;
    char* end = nullptr;
    long value = std::strtol(start, &end, 10);
    if (end == start || value <= 0 || value > 65535) {
        return false;
    }
    rtpPort = static_cast<uint16_t>(value);
    return true;
}

} // namespace

RtspServer::RtspServer(uint16_t port)
    : m_requestedPort(port),
      m_boundPort(0),
      m_listenFd(-1),
      m_running(false),
      m_fps(25),
      m_nextSessionId(1),
      m_sessionTimeoutSec(kDefaultSessionTimeoutSec),
      m_maxSessions(kDefaultMaxSessions),
      m_packetizer(0x4C435350u, 96, 1200) {
    m_sessionTimeoutSec = rtspEnvInt("LCSP_RTSP_SESSION_TIMEOUT",
                                     kDefaultSessionTimeoutSec, 5, 3600);
    m_maxSessions = static_cast<size_t>(rtspEnvInt(
        "LCSP_RTSP_MAX_CLIENTS", static_cast<int>(kDefaultMaxSessions), 1, 256));
}

RtspServer::~RtspServer() {
    stop();
}

void RtspServer::setFrameRate(int fps) {
    if (fps > 0) {
        m_fps = fps;
    }
}

void RtspServer::closeConn(ControlConn& conn) {
    std::lock_guard<std::mutex> lock(conn.mtx);
    if (!conn.closed) {
        if (conn.fd >= 0) {
            ::close(conn.fd);
            conn.fd = -1;
        }
        conn.closed = true;
    }
}

bool RtspServer::sendRaw(ControlConn& conn, const std::string& data) {
    std::lock_guard<std::mutex> lock(conn.mtx);
    if (conn.closed || conn.fd < 0) {
        return false;
    }
    size_t sent = 0;
    while (sent < data.size()) {
        ssize_t n = ::send(conn.fd, data.data() + sent, data.size() - sent, MSG_NOSIGNAL);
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

bool RtspServer::start(std::string* error) {
    if (m_running.load()) {
        if (error) *error = "RTSP server already running";
        return false;
    }

#ifdef SIGPIPE
    std::signal(SIGPIPE, SIG_IGN);
#endif

    int fd = ::socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        if (error) *error = std::string("socket() failed: ") + std::strerror(errno);
        return false;
    }
    int yes = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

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
    if (::listen(fd, 8) < 0) {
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
    try {
        m_acceptThread = std::thread(&RtspServer::acceptLoop, this);
    } catch (const std::exception& e) {
        m_running.store(false);
        ::close(m_listenFd);
        m_listenFd = -1;
        if (error) *error = std::string("failed to start accept thread: ") + e.what();
        return false;
    }
    return true;
}

void RtspServer::stop() {
    if (!m_running.exchange(false) && m_listenFd < 0 && !m_acceptThread.joinable()) {
        return;
    }

    if (m_acceptThread.joinable()) {
        m_acceptThread.join();
    }

    std::vector<std::shared_ptr<ControlConn>> controls;
    std::vector<std::thread> threads;
    {
        std::lock_guard<std::mutex> lock(m_controlsMutex);
        controls = m_controls;
        threads.swap(m_clientThreads);
    }
    for (size_t i = 0; i < controls.size(); ++i) {
        std::lock_guard<std::mutex> lock(controls[i]->mtx);
        if (!controls[i]->closed && controls[i]->fd >= 0) {
            ::shutdown(controls[i]->fd, SHUT_RDWR);
        }
    }
    for (size_t i = 0; i < threads.size(); ++i) {
        if (threads[i].joinable()) {
            threads[i].join();
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_sessionsMutex);
        for (size_t i = 0; i < m_sessions.size(); ++i) {
            std::lock_guard<std::mutex> slock(m_sessions[i]->mtx);
            m_sessions[i]->playing = false;
            if (m_sessions[i]->rtpFd >= 0) {
                ::close(m_sessions[i]->rtpFd);
                m_sessions[i]->rtpFd = -1;
            }
        }
        m_sessions.clear();
    }

    if (m_listenFd >= 0) {
        ::close(m_listenFd);
        m_listenFd = -1;
    }
    {
        std::lock_guard<std::mutex> lock(m_controlsMutex);
        m_controls.clear();
    }
}

void RtspServer::acceptLoop() {
    while (m_running.load()) {
        struct pollfd pfd;
        pfd.fd = m_listenFd;
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = ::poll(&pfd, 1, 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) continue;
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
            continue;
        }

        struct sockaddr_in peer;
        socklen_t peerLen = sizeof(peer);
        std::memset(&peer, 0, sizeof(peer));
        int cfd = ::accept(m_listenFd, reinterpret_cast<struct sockaddr*>(&peer), &peerLen);
        if (cfd < 0) {
            if (errno == EINTR) continue;
            if (!m_running.load()) break;
            continue;
        }

        struct timeval rcvTimeout;
        rcvTimeout.tv_sec = 0;
        rcvTimeout.tv_usec = 200 * 1000;
        ::setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &rcvTimeout, sizeof(rcvTimeout));

        std::shared_ptr<ControlConn> conn(new ControlConn(cfd));
        bool started = false;
        {
            std::lock_guard<std::mutex> lock(m_controlsMutex);
            if (m_running.load()) {
                m_controls.push_back(conn);
                try {
                    m_clientThreads.emplace_back(&RtspServer::handleClient, this, conn, peer);
                    started = true;
                } catch (...) {
                    m_controls.pop_back();
                }
            }
        }
        if (!started) {
            ::close(cfd);
        }
    }
}

void RtspServer::cleanupSession(const std::shared_ptr<Session>& session) {
    if (!session) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(m_sessionsMutex);
        for (std::vector<std::shared_ptr<Session> >::iterator it = m_sessions.begin();
             it != m_sessions.end(); ++it) {
            if (*it == session) {
                m_sessions.erase(it);
                break;
            }
        }
    }
    std::lock_guard<std::mutex> slock(session->mtx);
    session->playing = false;
    if (session->rtpFd >= 0) {
        ::close(session->rtpFd);
        session->rtpFd = -1;
    }
    if (!session->id.empty()) {
        std::cout << "[RtspServer] session closed: " << session->id << std::endl;
    }
}

bool RtspServer::buildSdp(int timeoutMs, std::string& sdp) {
    std::vector<uint8_t> sps;
    std::vector<uint8_t> pps;
    {
        std::unique_lock<std::mutex> lock(m_paramMutex);
        m_paramCv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                           [this] { return !m_sps.empty() && !m_pps.empty(); });
        if (m_sps.empty() || m_pps.empty()) {
            return false;
        }
        sps = m_sps;
        pps = m_pps;
    }

    std::string fmtp = "packetization-mode=1;sprop-parameter-sets=" +
                       base64Encode(sps) + "," + base64Encode(pps);
    if (sps.size() >= 4) {
        char plid[32];
        std::snprintf(plid, sizeof(plid), "profile-level-id=%02x%02x%02x;",
                      sps[1], sps[2], sps[3]);
        fmtp = std::string(plid) + fmtp;
    }

    std::ostringstream oss;
    oss << "v=0\r\n"
        << "o=- 0 0 IN IP4 127.0.0.1\r\n"
        << "s=LCSP Camera\r\n"
        << "c=IN IP4 0.0.0.0\r\n"
        << "t=0 0\r\n"
        << "a=control:*\r\n"
        << "m=video 0 RTP/AVP " << static_cast<int>(m_packetizer.payloadType()) << "\r\n"
        << "a=rtpmap:" << static_cast<int>(m_packetizer.payloadType()) << " H264/90000\r\n"
        << "a=fmtp:" << static_cast<int>(m_packetizer.payloadType()) << " " << fmtp << "\r\n"
        << "a=control:track1\r\n";
    sdp = oss.str();
    return true;
}

void RtspServer::onEncodedData(const uint8_t* data, size_t size, uint32_t frameIndex) {
    if (data == nullptr || size == 0 || !m_running.load()) {
        return;
    }

    std::vector<std::vector<uint8_t> > nals;
    RtpPacketizer::splitAnnexB(data, size, nals);
    if (nals.empty()) {
        return;
    }

    bool paramsUpdated = false;
    std::vector<uint8_t> newSps;
    std::vector<uint8_t> newPps;
    for (size_t i = 0; i < nals.size(); ++i) {
        if (nals[i].empty()) continue;
        const uint8_t type = nals[i][0] & 0x1F;
        if (type == 7) {
            newSps = nals[i];
        } else if (type == 8) {
            newPps = nals[i];
        }
    }
    if (!newSps.empty() || !newPps.empty()) {
        std::lock_guard<std::mutex> lock(m_paramMutex);
        if (!newSps.empty()) {
            m_sps = newSps;
            paramsUpdated = true;
        }
        if (!newPps.empty()) {
            m_pps = newPps;
            paramsUpdated = true;
        }
    }
    if (paramsUpdated) {
        m_paramCv.notify_all();
    }

    const int fps = (m_fps > 0) ? m_fps : 25;
    const uint32_t timestamp = static_cast<uint32_t>(
        (static_cast<uint64_t>(frameIndex) * 90000ULL) / static_cast<uint64_t>(fps));

    std::vector<std::vector<uint8_t> > packets;
    m_packetizer.packetizeNals(nals, timestamp, packets);
    if (packets.empty()) {
        return;
    }

    std::vector<std::shared_ptr<Session> > sessions;
    {
        std::lock_guard<std::mutex> lock(m_sessionsMutex);
        sessions = m_sessions;
    }

    for (size_t s = 0; s < sessions.size(); ++s) {
        std::shared_ptr<Session> session = sessions[s];
        std::lock_guard<std::mutex> slock(session->mtx);
        if (!session->playing || session->rtpFd < 0) {
            continue;
        }
        for (size_t p = 0; p < packets.size(); ++p) {
            ::sendto(session->rtpFd, packets[p].data(), packets[p].size(), 0,
                     reinterpret_cast<const struct sockaddr*>(&session->clientAddr),
                     sizeof(session->clientAddr));
        }
        // 正在持续收流的 PLAY 会话也算活跃，避免某些客户端不发 RTSP 保活时被误回收
        session->lastActivity = std::chrono::steady_clock::now();
    }
}

void RtspServer::handleClient(std::shared_ptr<ControlConn> conn, struct sockaddr_in peer) {
    std::string buffer;
    std::shared_ptr<Session> session;
    auto lastRequest = std::chrono::steady_clock::now();

    while (m_running.load()) {
        int fd = -1;
        {
            std::lock_guard<std::mutex> lock(conn->mtx);
            if (conn->closed || conn->fd < 0) break;
            fd = conn->fd;
        }
        char recvBuf[2048];
        ssize_t n = ::recv(fd, recvBuf, sizeof(recvBuf), 0);
        if (n == 0) {
            break;
        }
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                // SO_RCVTIMEO 到期：定期检查会话是否超时（客户端异常退出、
                // 不再发保活请求时回收会话）以及空闲控制连接
                const auto now = std::chrono::steady_clock::now();
                if (session) {
                    bool expired = false;
                    {
                        std::lock_guard<std::mutex> slock(session->mtx);
                        const long long idleSec = std::chrono::duration_cast<
                            std::chrono::seconds>(now - session->lastActivity).count();
                        expired = (idleSec >= m_sessionTimeoutSec);
                    }
                    if (expired) {
                        std::cout << "[RtspServer] session timeout (" << m_sessionTimeoutSec
                                  << "s), release session" << std::endl;
                        cleanupSession(session);
                        session.reset();
                        break; // 关闭超时的控制连接
                    }
                } else {
                    const long long idleSec = std::chrono::duration_cast<
                        std::chrono::seconds>(now - lastRequest).count();
                    if (idleSec >= kControlIdleTimeoutSec) {
                        break; // 尚未建立会话的空闲连接，回收线程
                    }
                }
                continue;
            }
            break;
        }
        buffer.append(recvBuf, static_cast<size_t>(n));

        for (;;) {
            size_t headerEnd = buffer.find("\r\n\r\n");
            if (headerEnd == std::string::npos) {
                break;
            }
            RtspRequest req;
            if (!parseRequest(buffer.substr(0, headerEnd), req)) {
                sendRaw(*conn, makeResponse(400, "0",
                        std::vector<std::pair<std::string, std::string> >(), ""));
                cleanupSession(session);
                closeConn(*conn);
                return;
            }
            size_t contentLength = 0;
            std::string cl = headerValue(req, "content-length");
            if (!cl.empty()) {
                contentLength = static_cast<size_t>(std::strtoul(cl.c_str(), nullptr, 10));
            }
            size_t totalLen = headerEnd + 4 + contentLength;
            if (buffer.size() < totalLen) {
                break;
            }
            buffer.erase(0, totalLen);

            const auto now = std::chrono::steady_clock::now();
            lastRequest = now;
            if (session) {
                std::lock_guard<std::mutex> slock(session->mtx);
                session->lastActivity = now;
            }

            const std::string cseq = headerValue(req, "cseq");
            const std::string transport = headerValue(req, "transport");
            const std::string url = req.url;

            if (req.method == "OPTIONS") {
                std::vector<std::pair<std::string, std::string> > headers;
                headers.push_back(std::make_pair(
                    "Public",
                    "OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER"));
                sendRaw(*conn, makeResponse(200, cseq, headers, ""));
            } else if (req.method == "DESCRIBE") {
                std::string sdp;
                if (!buildSdp(1500, sdp)) {
                    std::vector<std::pair<std::string, std::string> > headers;
                    headers.push_back(std::make_pair("Retry-After", "1"));
                    sendRaw(*conn, makeResponse(503, cseq, headers, ""));
                } else {
                    std::vector<std::pair<std::string, std::string> > headers;
                    std::string base = url;
                    if (!base.empty() && base[base.size() - 1] != '/') {
                        base += "/";
                    }
                    headers.push_back(std::make_pair("Content-Base", base));
                    headers.push_back(std::make_pair("Content-Type", "application/sdp"));
                    sendRaw(*conn, makeResponse(200, cseq, headers, sdp));
                }
            } else if (req.method == "SETUP") {
                // 未建立会话的新连接先检查客户端上限，超过则返回 503
                if (!session) {
                    size_t activeSessions = 0;
                    {
                        std::lock_guard<std::mutex> slock(m_sessionsMutex);
                        activeSessions = m_sessions.size();
                    }
                    if (activeSessions >= m_maxSessions) {
                        std::vector<std::pair<std::string, std::string> > headers;
                        headers.push_back(std::make_pair("Retry-After", "5"));
                        std::cout << "[RtspServer] max sessions reached ("
                                  << m_maxSessions << "), reject SETUP" << std::endl;
                        sendRaw(*conn, makeResponse(503, cseq, headers, ""));
                        continue;
                    }
                }
                std::string lowerTransport = toLower(transport);
                if (lowerTransport.find("tcp") != std::string::npos) {
                    sendRaw(*conn, makeResponse(461, cseq,
                             std::vector<std::pair<std::string, std::string> >(), ""));
                } else {
                    uint16_t clientPort = 0;
                    if (!parseClientPort(transport, clientPort)) {
                        sendRaw(*conn, makeResponse(461, cseq,
                                 std::vector<std::pair<std::string, std::string> >(), ""));
                    } else {
                        cleanupSession(session);
                        session.reset();

                        std::shared_ptr<Session> newSession(new Session());
                        newSession->rtpFd = ::socket(AF_INET, SOCK_DGRAM, 0);
                        if (newSession->rtpFd < 0) {
                            sendRaw(*conn, makeResponse(500, cseq,
                                     std::vector<std::pair<std::string, std::string> >(), ""));
                        } else {
                            struct sockaddr_in bindAddr;
                            std::memset(&bindAddr, 0, sizeof(bindAddr));
                            bindAddr.sin_family = AF_INET;
                            bindAddr.sin_addr.s_addr = htonl(INADDR_ANY);
                            bindAddr.sin_port = 0;
                            if (::bind(newSession->rtpFd,
                                       reinterpret_cast<struct sockaddr*>(&bindAddr),
                                       sizeof(bindAddr)) < 0) {
                                ::close(newSession->rtpFd);
                                newSession->rtpFd = -1;
                                sendRaw(*conn, makeResponse(500, cseq,
                                         std::vector<std::pair<std::string, std::string> >(), ""));
                            } else {
                                struct sockaddr_in local;
                                socklen_t localLen = sizeof(local);
                                std::memset(&local, 0, sizeof(local));
                                ::getsockname(newSession->rtpFd,
                                              reinterpret_cast<struct sockaddr*>(&local),
                                              &localLen);
                                newSession->serverRtpPort = ntohs(local.sin_port);
                                newSession->clientRtpPort = clientPort;
                                newSession->clientAddr = peer;
                                newSession->clientAddr.sin_port = htons(clientPort);
                                newSession->playing = false;
                                newSession->lastActivity = now;

                                {
                                    std::lock_guard<std::mutex> slock(m_sessionsMutex);
                                    std::ostringstream id;
                                    id << "LCSP" << m_nextSessionId++;
                                    newSession->id = id.str();
                                    m_sessions.push_back(newSession);
                                }
                                session = newSession;

                                std::ostringstream tr;
                                tr << "RTP/AVP;unicast;client_port=" << clientPort
                                   << "-" << (clientPort + 1)
                                   << ";server_port=" << newSession->serverRtpPort
                                   << "-" << (newSession->serverRtpPort + 1)
                                   << ";ssrc=";

                                char ssrcHex[16];
                                std::snprintf(ssrcHex, sizeof(ssrcHex), "%08x",
                                              m_packetizer.ssrc());
                                tr << ssrcHex;

                                std::vector<std::pair<std::string, std::string> > headers;
                                headers.push_back(std::make_pair("Transport", tr.str()));
                                headers.push_back(std::make_pair(
                                    "Session", newSession->id + ";timeout=" +
                                                   std::to_string(m_sessionTimeoutSec)));
                                sendRaw(*conn, makeResponse(200, cseq, headers, ""));
                            }
                        }
                    }
                }
            } else if (req.method == "PLAY") {
                if (!session) {
                    sendRaw(*conn, makeResponse(454, cseq,
                             std::vector<std::pair<std::string, std::string> >(), ""));
                } else {
                    {
                        std::lock_guard<std::mutex> slock(session->mtx);
                        session->playing = true;
                    }
                    std::vector<std::pair<std::string, std::string> > headers;
                    headers.push_back(std::make_pair("Session", session->id));
                    headers.push_back(std::make_pair("Range", "npt=0.000-"));
                    std::ostringstream rtpInfo;
                    rtpInfo << "url=" << url << "/track1;seq="
                            << m_packetizer.nextSequence() << ";rtptime=0";
                    headers.push_back(std::make_pair("RTP-Info", rtpInfo.str()));
                    sendRaw(*conn, makeResponse(200, cseq, headers, ""));
                }
            } else if (req.method == "PAUSE") {
                if (!session) {
                    sendRaw(*conn, makeResponse(454, cseq,
                             std::vector<std::pair<std::string, std::string> >(), ""));
                } else {
                    {
                        std::lock_guard<std::mutex> slock(session->mtx);
                        session->playing = false;
                    }
                    std::vector<std::pair<std::string, std::string> > headers;
                    headers.push_back(std::make_pair("Session", session->id));
                    sendRaw(*conn, makeResponse(200, cseq, headers, ""));
                }
            } else if (req.method == "TEARDOWN") {
                std::vector<std::pair<std::string, std::string> > headers;
                if (session) {
                    headers.push_back(std::make_pair("Session", session->id));
                    cleanupSession(session);
                    session.reset();
                }
                sendRaw(*conn, makeResponse(200, cseq, headers, ""));
            } else if (req.method == "GET_PARAMETER") {
                std::vector<std::pair<std::string, std::string> > headers;
                if (session) {
                    headers.push_back(std::make_pair("Session", session->id));
                }
                sendRaw(*conn, makeResponse(200, cseq, headers, ""));
            } else {
                std::vector<std::pair<std::string, std::string> > headers;
                headers.push_back(std::make_pair(
                    "Public",
                    "OPTIONS, DESCRIBE, SETUP, PLAY, PAUSE, TEARDOWN, GET_PARAMETER"));
                sendRaw(*conn, makeResponse(405, cseq, headers, ""));
            }
        }
    }

    cleanupSession(session);
    closeConn(*conn);
}

} // namespace lcsp
