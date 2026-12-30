#include "protocol/frame_codec.h"

#include <stdexcept>

namespace lcsp {

namespace {

uint16_t readBe16(const uint8_t* p) {
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBe32(const uint8_t* p) {
    return (static_cast<uint32_t>(p[0]) << 24) |
           (static_cast<uint32_t>(p[1]) << 16) |
           (static_cast<uint32_t>(p[2]) << 8) |
           static_cast<uint32_t>(p[3]);
}

void putBe16(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void putBe32(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>((v >> 24) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>(v & 0xFF));
}

void setError(std::string* error, const std::string& msg) {
    if (error) {
        *error = msg;
    }
}

uint8_t typeToWire(MessageType type) {
    switch (type) {
        case MessageType::Request:  return 0x01;
        case MessageType::Response: return 0x02;
        case MessageType::Event:    return 0x03;
    }
    throw std::invalid_argument("invalid MessageType");
}

bool typeFromWire(uint8_t raw, MessageType& out) {
    switch (raw) {
        case 0x01: out = MessageType::Request;  return true;
        case 0x02: out = MessageType::Response; return true;
        case 0x03: out = MessageType::Event;    return true;
        default: return false;
    }
}

bool parseHeader(const uint8_t* p, size_t size, Header& header, std::string* error) {
    if (size < kHeaderSize) {
        setError(error, "frame header too short");
        return false;
    }
    if (p[0] != kMagic0 || p[1] != kMagic1) {
        setError(error, "bad magic");
        return false;
    }
    if (p[2] != kProtocolVersion) {
        setError(error, "unsupported protocol version");
        return false;
    }

    MessageType type;
    if (!typeFromWire(p[3], type)) {
        setError(error, "invalid message type");
        return false;
    }

    const uint32_t payloadLen = readBe32(p + 12);
    if (payloadLen > kMaxPayloadLen) {
        setError(error, "payload length exceeds limit");
        return false;
    }

    header.version = p[2];
    header.type = type;
    header.code = static_cast<MessageCode>(readBe16(p + 4));
    header.status = readBe16(p + 6);
    header.seq = readBe32(p + 8);
    header.payloadLen = payloadLen;
    return true;
}

} // namespace

uint32_t crc32(const uint8_t* data, size_t size) {
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < size; ++i) {
        crc ^= static_cast<uint32_t>(data[i]);
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 1u) {
                crc = (crc >> 1) ^ 0xEDB88320u;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc ^ 0xFFFFFFFFu;
}

std::vector<uint8_t> encodeFrame(MessageType type, MessageCode code,
                                 uint16_t status, uint32_t seq,
                                 const std::vector<uint8_t>& payload) {
    if (payload.size() > kMaxPayloadLen) {
        throw std::invalid_argument("payload exceeds kMaxPayloadLen");
    }
    const uint8_t wireType = typeToWire(type);

    std::vector<uint8_t> out;
    out.reserve(kHeaderSize + payload.size() + kCrcSize);

    out.push_back(kMagic0);
    out.push_back(kMagic1);
    out.push_back(kProtocolVersion);
    out.push_back(wireType);
    putBe16(out, toWire(code));
    putBe16(out, status);
    putBe32(out, seq);
    putBe32(out, static_cast<uint32_t>(payload.size()));
    out.insert(out.end(), payload.begin(), payload.end());

    const uint32_t crc = crc32(out.data(), out.size());
    putBe32(out, crc);
    return out;
}

std::vector<uint8_t> encodeFrame(const Frame& frame) {
    return encodeFrame(frame.header.type, frame.header.code,
                       frame.header.status, frame.header.seq,
                       frame.payload);
}

bool decodeFrame(const uint8_t* data, size_t size, Frame& out,
                 std::string* error) {
    if (data == nullptr) {
        setError(error, "frame data is null");
        return false;
    }
    Header header;
    if (!parseHeader(data, size, header, error)) {
        return false;
    }

    const size_t total = kHeaderSize + static_cast<size_t>(header.payloadLen) + kCrcSize;
    if (size != total) {
        setError(error, "frame total size mismatch");
        return false;
    }

    const uint32_t expected = crc32(data, kHeaderSize + header.payloadLen);
    const uint32_t actual = readBe32(data + kHeaderSize + header.payloadLen);
    if (expected != actual) {
        setError(error, "CRC mismatch");
        return false;
    }

    Frame frame;
    frame.header = header;
    frame.payload.assign(data + kHeaderSize, data + kHeaderSize + header.payloadLen);
    out = frame;
    return true;
}

void FrameStreamDecoder::append(const uint8_t* data, size_t size) {
    if (data == nullptr || size == 0) {
        return;
    }
    m_buffer.insert(m_buffer.end(), data, data + size);
}

FrameStreamDecoder::Result FrameStreamDecoder::next(Frame& out, std::string* error) {
    if (m_buffer.size() < kHeaderSize) {
        return kNeedMore;
    }

    Header header;
    if (!parseHeader(m_buffer.data(), m_buffer.size(), header, error)) {
        return kError;
    }

    const size_t total = kHeaderSize + static_cast<size_t>(header.payloadLen) + kCrcSize;
    if (m_buffer.size() < total) {
        return kNeedMore;
    }

    const uint32_t expected = crc32(m_buffer.data(), kHeaderSize + header.payloadLen);
    const uint32_t actual = readBe32(m_buffer.data() + kHeaderSize + header.payloadLen);
    if (expected != actual) {
        setError(error, "CRC mismatch");
        return kError;
    }

    Frame frame;
    frame.header = header;
    frame.payload.assign(m_buffer.begin() + kHeaderSize,
                         m_buffer.begin() + kHeaderSize + header.payloadLen);
    m_buffer.erase(m_buffer.begin(), m_buffer.begin() + total);
    out = frame;
    return kFrameReady;
}

void FrameStreamDecoder::reset() {
    m_buffer.clear();
}

size_t FrameStreamDecoder::bufferedBytes() const {
    return m_buffer.size();
}

} // namespace lcsp
