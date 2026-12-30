#ifndef LCSP_FRAME_CODEC_H
#define LCSP_FRAME_CODEC_H

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "protocol/protocol.h"

namespace lcsp {

// 标准 IEEE 802.3 CRC32（多项式 0xEDB88320，初值/结果异或 0xFFFFFFFF）
uint32_t crc32(const uint8_t* data, size_t size);

// 编码一帧：16B Header + payload + 4B CRC32（大端）。
// payload 超过 kMaxPayloadLen 或 type 非法时抛出 std::invalid_argument。
std::vector<uint8_t> encodeFrame(MessageType type, MessageCode code,
                                 uint16_t status, uint32_t seq,
                                 const std::vector<uint8_t>& payload = std::vector<uint8_t>());

std::vector<uint8_t> encodeFrame(const Frame& frame);

// 解码完整的一帧（用于已知整帧内存）；校验 magic/version/type/length/CRC。
bool decodeFrame(const uint8_t* data, size_t size, Frame& out,
                 std::string* error = nullptr);

// 面向 TCP 字节流的增量解码器：
//   append() 可灌入任意长度数据（可能包含半帧或多帧）；
//   next() 每次取出一个完整帧：
//     kNeedMore  - 数据不够，等下一次 append
//     kFrameReady- 取到一帧，out 有效，缓冲区已消费该帧
//     kError     - 协议错误（magic/version/length/CRC/type 非法），调用方应断开连接
class FrameStreamDecoder {
public:
    enum Result {
        kNeedMore = 0,
        kFrameReady = 1,
        kError = -1
    };

    void append(const uint8_t* data, size_t size);
    Result next(Frame& out, std::string* error = nullptr);
    void reset();
    size_t bufferedBytes() const;

private:
    std::vector<uint8_t> m_buffer;
};

} // namespace lcsp

#endif // LCSP_FRAME_CODEC_H
