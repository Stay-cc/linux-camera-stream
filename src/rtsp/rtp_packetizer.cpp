#include "rtsp/rtp_packetizer.h"

#include <algorithm>

namespace lcsp {

namespace {

bool findStartCode(const uint8_t* data, size_t size, size_t from,
                   size_t& codeStart, size_t& prefixLen) {
    if (from + 2 >= size) {
        return false;
    }
    for (size_t i = from; i + 2 < size; ++i) {
        if (data[i] == 0x00 && data[i + 1] == 0x00 && data[i + 2] == 0x01) {
            if (i > from && data[i - 1] == 0x00) {
                codeStart = i - 1;
                prefixLen = 4;
            } else if (i == from && from > 0 && data[i - 1] == 0x00) {
                codeStart = i - 1;
                prefixLen = 4;
            } else {
                codeStart = i;
                prefixLen = 3;
            }
            return true;
        }
    }
    return false;
}

} // namespace

RtpPacketizer::RtpPacketizer(uint32_t ssrc, uint8_t payloadType, size_t maxPayloadSize)
    : m_ssrc(ssrc),
      m_payloadType(payloadType),
      m_maxPayloadSize(std::max<size_t>(maxPayloadSize, 16)),
      m_sequence(0) {}

void RtpPacketizer::splitAnnexB(const uint8_t* data, size_t size,
                                std::vector<std::vector<uint8_t>>& nals) {
    nals.clear();
    if (data == nullptr || size < 3) {
        return;
    }

    size_t codeStart = 0;
    size_t prefixLen = 0;
    if (!findStartCode(data, size, 0, codeStart, prefixLen)) {
        return;
    }

    while (true) {
        const size_t payloadStart = codeStart + prefixLen;
        size_t nextStart = 0;
        size_t nextPrefix = 0;
        const bool hasNext = findStartCode(data, size, payloadStart, nextStart, nextPrefix);
        const size_t nalEnd = hasNext ? nextStart : size;
        if (nalEnd > payloadStart) {
            nals.push_back(std::vector<uint8_t>(data + payloadStart, data + nalEnd));
        }
        if (!hasNext) {
            break;
        }
        codeStart = nextStart;
        prefixLen = nextPrefix;
    }
}

void RtpPacketizer::appendPacket(std::vector<std::vector<uint8_t>>& packets,
                                 const uint8_t* payload, size_t payloadSize,
                                 uint32_t timestamp, bool marker) {
    std::vector<uint8_t> packet;
    packet.reserve(12 + payloadSize);

    const uint16_t seq = m_sequence.fetch_add(1);

    packet.push_back(0x80); // V=2, P=0, X=0, CC=0
    packet.push_back(static_cast<uint8_t>((marker ? 0x80 : 0x00) |
                                          (m_payloadType & 0x7F)));
    packet.push_back(static_cast<uint8_t>((seq >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(seq & 0xFF));
    packet.push_back(static_cast<uint8_t>((timestamp >> 24) & 0xFF));
    packet.push_back(static_cast<uint8_t>((timestamp >> 16) & 0xFF));
    packet.push_back(static_cast<uint8_t>((timestamp >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(timestamp & 0xFF));
    packet.push_back(static_cast<uint8_t>((m_ssrc >> 24) & 0xFF));
    packet.push_back(static_cast<uint8_t>((m_ssrc >> 16) & 0xFF));
    packet.push_back(static_cast<uint8_t>((m_ssrc >> 8) & 0xFF));
    packet.push_back(static_cast<uint8_t>(m_ssrc & 0xFF));

    if (payloadSize > 0) {
        packet.insert(packet.end(), payload, payload + payloadSize);
    }
    packets.push_back(std::move(packet));
}

void RtpPacketizer::packetizeNals(const std::vector<std::vector<uint8_t>>& nals,
                                  uint32_t timestamp,
                                  std::vector<std::vector<uint8_t>>& packets) {
    packets.clear();
    if (nals.empty()) {
        return;
    }

    for (size_t i = 0; i < nals.size(); ++i) {
        const std::vector<uint8_t>& nal = nals[i];
        if (nal.empty()) {
            continue;
        }
        const bool lastNal = (i + 1 == nals.size());

        if (nal.size() <= m_maxPayloadSize) {
            appendPacket(packets, nal.data(), nal.size(), timestamp, lastNal);
            continue;
        }

        // FU-A：分片载荷开头为 FU indicator + FU header，其后是原始 NAL 去头后的数据
        const uint8_t nalHeader = nal[0];
        const uint8_t fuIndicator = static_cast<uint8_t>((nalHeader & 0xE0) | 28);
        const size_t maxFragmentData = m_maxPayloadSize - 2;
        const size_t dataOffset = 1; // 跳过原始 NAL header
        size_t offset = dataOffset;

        while (offset < nal.size()) {
            const size_t remaining = nal.size() - offset;
            const size_t chunk = std::min(maxFragmentData, remaining);
            const bool first = (offset == dataOffset);
            const bool last = (offset + chunk == nal.size());

            uint8_t fuHeader = static_cast<uint8_t>(nalHeader & 0x1F);
            if (first) fuHeader |= 0x80;
            if (last)  fuHeader |= 0x40;

            std::vector<uint8_t> payload;
            payload.reserve(2 + chunk);
            payload.push_back(fuIndicator);
            payload.push_back(fuHeader);
            payload.insert(payload.end(), nal.begin() + offset, nal.begin() + offset + chunk);

            appendPacket(packets, payload.data(), payload.size(), timestamp,
                         lastNal && last);
            offset += chunk;
        }
    }
}

void RtpPacketizer::packetize(const uint8_t* data, size_t size, uint32_t timestamp,
                              std::vector<std::vector<uint8_t>>& packets) {
    std::vector<std::vector<uint8_t>> nals;
    splitAnnexB(data, size, nals);
    packetizeNals(nals, timestamp, packets);
}

} // namespace lcsp
