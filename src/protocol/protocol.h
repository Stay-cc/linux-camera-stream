#ifndef LCSP_PROTOCOL_H
#define LCSP_PROTOCOL_H

#include <cstdint>
#include <cstddef>
#include <vector>

namespace lcsp {

// ---------------------------------------------------------------------------
// 帧头常量（见 docs/control_protocol.md）
// 所有多字节整数使用网络字节序（大端）
// ---------------------------------------------------------------------------
const uint8_t kMagic0 = 0xCA;
const uint8_t kMagic1 = 0xFE;
const uint8_t kProtocolVersion = 0x01;

const size_t kHeaderSize = 16;   // magic2 + ver1 + type1 + code2 + status2 + seq4 + len4
const size_t kCrcSize = 4;
const uint32_t kMaxPayloadLen = 16384;
const size_t kMaxPacketSize = kHeaderSize + kMaxPayloadLen + kCrcSize;

const uint16_t kDefaultControlPort = 9000;

// 消息类型
enum class MessageType : uint8_t {
    Request  = 0x01,
    Response = 0x02,
    Event    = 0x03
};

// 命令与事件号（cmd_id 字段统一用这个枚举表示）
enum class MessageCode : uint16_t {
    // 基础/设备
    Ping                = 0x0001,
    GetDeviceInfo       = 0x0010,
    GetParamCapabilities= 0x0011,

    // 参数
    GetParam            = 0x0020,
    SetParam            = 0x0021,

    // 流
    GetStreamStatus     = 0x0030,
    StreamConfigure     = 0x0031,
    StreamStart         = 0x0032,
    StreamStop          = 0x0033,

    // 事件（服务端 -> 客户端）
    EventStreamState    = 0x8001,
    EventStreamStats    = 0x8002,
    EventParamChanged   = 0x8003
};

// RESPONSE 状态码
enum class StatusCode : uint16_t {
    Ok                  = 0x0000,
    InvalidArgument     = 0x0001,
    UnknownCommand      = 0x0002,
    Unsupported         = 0x0003,
    InvalidState        = 0x0004,
    Busy                = 0x0005,
    NotFound            = 0x0006,
    InternalError       = 0x0100,
    IoError             = 0x0101,
    ResourceError       = 0x0102
};

// 流状态（tag 0x3006 的取值）
enum class StreamState : uint8_t {
    Idle      = 0,
    Starting  = 1,
    Streaming = 2,
    Stopping  = 3,
    Error     = 4
};

// 参数 ID（tag 0x2001 的取值）
enum class ParamId : uint16_t {
    Exposure   = 0x0001,
    Gain       = 0x0002,
    Brightness = 0x0003
};

// TLV tag 常量
namespace tag {
const uint16_t kErrorText       = 0x0001;

const uint16_t kModel           = 0x1001;
const uint16_t kFirmware        = 0x1002;
const uint16_t kSerial          = 0x1003;
const uint16_t kApiVersion      = 0x1004;

const uint16_t kParamId         = 0x2001;
const uint16_t kParamValue      = 0x2002;
const uint16_t kParamName       = 0x2003;
const uint16_t kParamMin        = 0x2004;
const uint16_t kParamMax        = 0x2005;
const uint16_t kParamStep       = 0x2006;
const uint16_t kParamDefault    = 0x2007;
const uint16_t kParamDesc       = 0x2010;  // container

const uint16_t kStreamUrl       = 0x3001;
const uint16_t kWidth           = 0x3002;
const uint16_t kHeight          = 0x3003;
const uint16_t kFps             = 0x3004;
const uint16_t kBitrate         = 0x3005;
const uint16_t kState           = 0x3006;
const uint16_t kFrameCount      = 0x3007;
const uint16_t kDropCount       = 0x3008;
const uint16_t kCodec           = 0x3009;
const uint16_t kActualFpsX100   = 0x300A;
const uint16_t kStreamError     = 0x300B;
const uint16_t kReconnectCount  = 0x300C;  // u64：断连重连成功恢复次数
const uint16_t kReconnectAttempts = 0x300D; // u64：重开设备的尝试次数
const uint16_t kQueueDropCount    = 0x300E;  // u64：队列满丢弃的新帧数
const uint16_t kEncodeMsX100      = 0x300F;  // u32：单帧编码平均耗时（0.01ms）
const uint16_t kEncodeP95MsX100   = 0x3010;  // u32：编码耗时 P95（0.01ms，最近 600 帧）
const uint16_t kEncodeP99MsX100   = 0x3011;  // u32：编码耗时 P99（0.01ms）
const uint16_t kEncodeMaxMsX100   = 0x3012;  // u32：编码耗时最大值（0.01ms）
} // namespace tag

// 解码后的帧头（payloadLen 由帧解析填充）
struct Header {
    uint8_t version;
    MessageType type;
    MessageCode code;
    uint16_t status;
    uint32_t seq;
    uint32_t payloadLen;
};

struct Frame {
    Header header;
    std::vector<uint8_t> payload;
};

// 小工具：把枚举转成协议里的整数值
inline uint16_t toWire(StatusCode s) { return static_cast<uint16_t>(s); }
inline uint16_t toWire(MessageCode c) { return static_cast<uint16_t>(c); }
inline uint16_t toWire(ParamId p) { return static_cast<uint16_t>(p); }
inline uint8_t toWire(StreamState s) { return static_cast<uint8_t>(s); }

} // namespace lcsp

#endif // LCSP_PROTOCOL_H
