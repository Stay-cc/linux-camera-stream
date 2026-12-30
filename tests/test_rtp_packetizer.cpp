#include <cstdint>
#include <iostream>
#include <vector>

#include "rtsp/rtp_packetizer.h"

using namespace lcsp;

namespace {

int g_checks = 0;
int g_failures = 0;

#define CHECK(cond)                                                          \
    do {                                                                     \
        ++g_checks;                                                          \
        if (!(cond)) {                                                       \
            std::cerr << __FILE__ << ":" << __LINE__                         \
                      << ": CHECK failed: " #cond << std::endl;             \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

void testSplitAnnexB() {
    // SPS NAL(4B start code) + IDR NAL(3B start code)
    std::vector<uint8_t> stream = {
        0x00, 0x00, 0x00, 0x01, 0x67, 0x42, 0x00, 0x1F,
        0x00, 0x00, 0x01, 0x65, 0xAA, 0xBB, 0xCC
    };
    std::vector<std::vector<uint8_t>> nals;
    RtpPacketizer::splitAnnexB(stream.data(), stream.size(), nals);
    CHECK(nals.size() == 2);
    if (nals.size() == 2) {
        CHECK(nals[0].size() == 4);
        CHECK(nals[0][0] == 0x67);
        CHECK(nals[1].size() == 4);
        CHECK(nals[1][0] == 0x65);
        CHECK(nals[1][3] == 0xCC);
    }

    std::vector<std::vector<uint8_t>> empty;
    RtpPacketizer::splitAnnexB(nullptr, 0, empty);
    CHECK(empty.empty());
}

void testSingleNalAndFuA() {
    std::vector<uint8_t> sps = {0x67, 0x42, 0x00, 0x1F, 0x9A};
    std::vector<uint8_t> idr;
    idr.push_back(0x65);
    for (int i = 0; i < 299; ++i) {
        idr.push_back(static_cast<uint8_t>(i & 0xFF));
    }

    std::vector<std::vector<uint8_t>> nals;
    nals.push_back(sps);
    nals.push_back(idr);

    RtpPacketizer packetizer(0x11223344u, 96, 100);
    std::vector<std::vector<uint8_t>> packets;
    const uint32_t ts = 3600;
    packetizer.packetizeNals(nals, ts, packets);

    // SPS 1 包 + IDR 分成 4 个 FU-A 包（每片数据 max 98 字节）
    CHECK(packets.size() == 5);
    if (packets.size() != 5) {
        return;
    }

    // 每个 RTP 包的公共头部
    for (size_t i = 0; i < packets.size(); ++i) {
        const std::vector<uint8_t>& p = packets[i];
        CHECK(p.size() >= 12);
        CHECK(p[0] == 0x80);
        CHECK((p[1] & 0x7F) == 96);
        const uint16_t seq = static_cast<uint16_t>((p[2] << 8) | p[3]);
        CHECK(seq == i);
        const uint32_t pTs = (static_cast<uint32_t>(p[4]) << 24) |
                             (static_cast<uint32_t>(p[5]) << 16) |
                             (static_cast<uint32_t>(p[6]) << 8) |
                             static_cast<uint32_t>(p[7]);
        CHECK(pTs == ts);
        const uint32_t ssrc = (static_cast<uint32_t>(p[8]) << 24) |
                              (static_cast<uint32_t>(p[9]) << 16) |
                              (static_cast<uint32_t>(p[10]) << 8) |
                              static_cast<uint32_t>(p[11]);
        CHECK(ssrc == 0x11223344u);
    }

    // 第 0 包为单 NAL SPS，不带 marker
    CHECK((packets[0][1] & 0x80) == 0);
    CHECK(packets[0].size() == 12 + sps.size());
    CHECK(packets[0][12] == 0x67);

    // 第 1~4 包为 FU-A
    std::vector<uint8_t> rebuilt;
    rebuilt.push_back(0x65); // 原始 NAL header
    for (size_t i = 1; i < packets.size(); ++i) {
        const std::vector<uint8_t>& p = packets[i];
        CHECK(p.size() > 12 + 2);
        const uint8_t fuIndicator = p[12];
        const uint8_t fuHeader = p[13];
        CHECK((fuIndicator & 0x1F) == 28);       // FU-A
        CHECK((fuHeader & 0x1F) == 5);           // 原始类型 IDR
        CHECK((fuHeader & 0x80) != 0 ? (i == 1) : true);
        CHECK((fuHeader & 0x40) != 0 ? (i == packets.size() - 1) : true);
        const bool marker = (p[1] & 0x80) != 0;
        CHECK(marker == (i == packets.size() - 1));
        rebuilt.insert(rebuilt.end(), p.begin() + 14, p.end());
    }
    CHECK(rebuilt == idr);

    CHECK(packetizer.nextSequence() == 5);
}

} // namespace

int main() {
    testSplitAnnexB();
    testSingleNalAndFuA();
    std::cout << "rtp packetizer tests: " << (g_checks - g_failures)
              << "/" << g_checks << " checks passed" << std::endl;
    return g_failures == 0 ? 0 : 1;
}
