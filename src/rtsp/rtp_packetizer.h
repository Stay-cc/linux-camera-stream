#ifndef LCSP_RTP_PACKETIZER_H
#define LCSP_RTP_PACKETIZER_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace lcsp {

// H.264 over RTP 打包器（RFC 6184 最小实现）：
//   - Annex-B 起始码拆 NAL 单元；
//   - NAL <= maxPayloadSize：单 NAL 单元包；
//   - NAL >  maxPayloadSize：FU-A 分片（首片 S=1，末片 E=1）；
//   - RTP 头：V=2, PT=96, 90kHz 时间戳由调用方传入，marker 在每帧最后一个包置 1。
class RtpPacketizer {
public:
    RtpPacketizer(uint32_t ssrc, uint8_t payloadType = 96, size_t maxPayloadSize = 1200);

    // 解析 Annex-B 码流中的 NAL 单元（返回的 NAL 不含起始码）
    static void splitAnnexB(const uint8_t* data, size_t size,
                            std::vector<std::vector<uint8_t>>& nals);

    // 直接对 Annex-B 数据切 NAL 并打包
    void packetize(const uint8_t* data, size_t size, uint32_t timestamp,
                   std::vector<std::vector<uint8_t>>& packets);

    // 对已经拆好的 NAL 列表打包（同一帧的所有 NAL 使用同一个 timestamp）
    void packetizeNals(const std::vector<std::vector<uint8_t>>& nals,
                       uint32_t timestamp,
                       std::vector<std::vector<uint8_t>>& packets);

    uint16_t nextSequence() const { return m_sequence.load(); }
    uint32_t ssrc() const { return m_ssrc; }
    uint8_t payloadType() const { return m_payloadType; }

private:
    void appendPacket(std::vector<std::vector<uint8_t>>& packets,
                      const uint8_t* payload, size_t payloadSize,
                      uint32_t timestamp, bool marker);

    uint32_t m_ssrc;
    uint8_t m_payloadType;
    size_t m_maxPayloadSize;
    mutable std::atomic<uint16_t> m_sequence;
};

} // namespace lcsp

#endif // LCSP_RTP_PACKETIZER_H
