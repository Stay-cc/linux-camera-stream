#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

#include "protocol/frame_codec.h"
#include "protocol/protocol.h"
#include "protocol/tlv.h"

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

void testCrc32() {
    const uint8_t sample[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    CHECK(crc32(sample, sizeof(sample)) == 0xCBF43926u);
    CHECK(crc32(nullptr, 0) == 0x00000000u);
}

void testTlvScalars() {
    TlvBuilder b;
    b.addU8(tag::kState, 2);
    b.addU16(tag::kWidth, 1280);
    b.addU16(tag::kHeight, 720);
    b.addU32(tag::kBitrate, 1000000u);
    b.addU64(tag::kFrameCount, 1234567890123ULL);
    b.addI32(tag::kParamValue, -42);
    b.addString(tag::kModel, "LCSP-Cam");

    std::vector<TlvView> tlvs;
    std::string err;
    CHECK(parseTlvs(b.bytes().data(), b.bytes().size(), tlvs, &err));
    CHECK(err.empty());
    CHECK(tlvs.size() == 7);

    const TlvView* v = findTlv(tlvs, tag::kState);
    uint8_t state = 0;
    CHECK(v != nullptr && readU8(*v, state) && state == 2);

    v = findTlv(tlvs, tag::kWidth);
    uint16_t width = 0;
    CHECK(v != nullptr && readU16(*v, width) && width == 1280);

    v = findTlv(tlvs, tag::kHeight);
    uint16_t height = 0;
    CHECK(v != nullptr && readU16(*v, height) && height == 720);

    v = findTlv(tlvs, tag::kBitrate);
    uint32_t bitrate = 0;
    CHECK(v != nullptr && readU32(*v, bitrate) && bitrate == 1000000u);

    v = findTlv(tlvs, tag::kFrameCount);
    uint64_t frames = 0;
    CHECK(v != nullptr && readU64(*v, frames) && frames == 1234567890123ULL);

    v = findTlv(tlvs, tag::kParamValue);
    int32_t value = 0;
    CHECK(v != nullptr && readI32(*v, value) && value == -42);

    v = findTlv(tlvs, tag::kModel);
    std::string model;
    CHECK(v != nullptr && readString(*v, model) && model == "LCSP-Cam");

    // 类型不匹配必须失败
    v = findTlv(tlvs, tag::kWidth);
    CHECK(v != nullptr && !readU8(*v, state));

    // 不存在的 tag
    CHECK(findTlv(tlvs, 0x7FFE) == nullptr);
}

void testTlvContainerAndUnknownTag() {
    TlvBuilder desc;
    desc.addU16(tag::kParamId, toWire(ParamId::Exposure));
    desc.addString(tag::kParamName, "exposure");
    desc.addI32(tag::kParamMin, 1);
    desc.addI32(tag::kParamMax, 10000);
    desc.addI32(tag::kParamStep, 1);
    desc.addI32(tag::kParamDefault, 156);

    TlvBuilder payload;
    payload.addU8(0x7FFE, 7);  // 未知 tag：解析器应保留并按长度跳过
    payload.addContainer(tag::kParamDesc, desc);
    payload.addU16(tag::kWidth, 640);

    std::vector<TlvView> tlvs;
    std::string err;
    CHECK(parseTlvs(payload.bytes().data(), payload.bytes().size(), tlvs, &err));
    CHECK(tlvs.size() == 3);
    CHECK(findTlv(tlvs, 0x7FFE) != nullptr);

    const TlvView* container = findTlv(tlvs, tag::kParamDesc);
    CHECK(container != nullptr);
    if (!container) {
        return;
    }

    std::vector<TlvView> children;
    CHECK(parseTlvs(container->value, container->length, children, &err));
    CHECK(children.size() == 6);

    const TlvView* pid = findTlv(children, tag::kParamId);
    uint16_t paramId = 0;
    CHECK(pid != nullptr && readU16(*pid, paramId) &&
          paramId == toWire(ParamId::Exposure));

    const TlvView* name = findTlv(children, tag::kParamName);
    std::string nameStr;
    CHECK(name != nullptr && readString(*name, nameStr) && nameStr == "exposure");

    const TlvView* maxv = findTlv(children, tag::kParamMax);
    int32_t maxValue = 0;
    CHECK(maxv != nullptr && readI32(*maxv, maxValue) && maxValue == 10000);

    const TlvView* def = findTlv(children, tag::kParamDefault);
    int32_t defaultValue = 0;
    CHECK(def != nullptr && readI32(*def, defaultValue) && defaultValue == 156);
}

void testTlvMalformed() {
    std::vector<TlvView> tlvs;
    std::string err;

    const uint8_t truncatedHeader[] = {0x20, 0x01, 0x00};
    CHECK(!parseTlvs(truncatedHeader, sizeof(truncatedHeader), tlvs, &err));
    CHECK(!err.empty());

    err.clear();
    const uint8_t truncatedValue[] = {0x20, 0x01, 0x00, 0x04, 0x01};
    CHECK(!parseTlvs(truncatedValue, sizeof(truncatedValue), tlvs, &err));
    CHECK(!err.empty());

    // 空 payload 是合法的
    err.clear();
    CHECK(parseTlvs(nullptr, 0, tlvs, &err));
    CHECK(tlvs.empty());
}

void testFrameLayoutAndRoundtrip() {
    TlvBuilder payload;
    payload.addU16(tag::kParamId, toWire(ParamId::Exposure));
    payload.addI32(tag::kParamValue, 100000);

    const uint32_t seq = 0x11223344u;
    const std::vector<uint8_t> wire = encodeFrame(
        MessageType::Request, MessageCode::SetParam, 0, seq, payload.bytes());

    CHECK(wire.size() == kHeaderSize + payload.bytes().size() + kCrcSize);
    CHECK(wire[0] == kMagic0);
    CHECK(wire[1] == kMagic1);
    CHECK(wire[2] == kProtocolVersion);
    CHECK(wire[3] == 0x01);  // REQUEST
    CHECK(wire[4] == 0x00 && wire[5] == 0x21);  // SET_PARAM = 0x0021
    CHECK(wire[6] == 0x00 && wire[7] == 0x00);  // status
    CHECK(wire[8] == 0x11 && wire[9] == 0x22 &&
          wire[10] == 0x33 && wire[11] == 0x44);
    CHECK(wire[12] == 0x00 && wire[13] == 0x00 &&
          wire[14] == 0x00 && wire[15] == static_cast<uint8_t>(payload.bytes().size()));

    Frame decoded;
    std::string err;
    CHECK(decodeFrame(wire.data(), wire.size(), decoded, &err));
    CHECK(decoded.header.version == kProtocolVersion);
    CHECK(decoded.header.type == MessageType::Request);
    CHECK(decoded.header.code == MessageCode::SetParam);
    CHECK(decoded.header.status == 0);
    CHECK(decoded.header.seq == seq);
    CHECK(decoded.header.payloadLen == payload.bytes().size());
    CHECK(decoded.payload == payload.bytes());

    std::vector<TlvView> tlvs;
    CHECK(parseTlvs(decoded.payload.data(), decoded.payload.size(), tlvs, &err));
    CHECK(tlvs.size() == 2);
}

void testFrameErrors() {
    TlvBuilder payload;
    payload.addString(tag::kModel, "Cam");
    const std::vector<uint8_t> good = encodeFrame(
        MessageType::Response, MessageCode::GetDeviceInfo,
        toWire(StatusCode::Ok), 7, payload.bytes());

    Frame decoded;
    std::string err;

    // CRC 篡改
    std::vector<uint8_t> bad = good;
    bad.back() ^= 0x01;
    CHECK(!decodeFrame(bad.data(), bad.size(), decoded, &err));
    CHECK(err.find("CRC") != std::string::npos);

    // magic 错误
    bad = good;
    bad[0] = 0x00;
    CHECK(!decodeFrame(bad.data(), bad.size(), decoded, &err));

    // version 错误
    bad = good;
    bad[2] = 0x02;
    CHECK(!decodeFrame(bad.data(), bad.size(), decoded, &err));

    // type 错误
    bad = good;
    bad[3] = 0x09;
    CHECK(!decodeFrame(bad.data(), bad.size(), decoded, &err));

    // 截断（少一个字节）
    CHECK(!decodeFrame(good.data(), good.size() - 1, decoded, &err));

    // payload 超限（构造 16B 头，payload_len=16385）
    std::vector<uint8_t> oversized(kHeaderSize, 0);
    oversized[0] = kMagic0;
    oversized[1] = kMagic1;
    oversized[2] = kProtocolVersion;
    oversized[3] = 0x01;
    oversized[12] = 0x00;
    oversized[13] = 0x00;
    oversized[14] = 0x40;
    oversized[15] = 0x01;  // 16385
    FrameStreamDecoder decoder;
    decoder.append(oversized.data(), oversized.size());
    CHECK(decoder.next(decoded, &err) == FrameStreamDecoder::kError);

    // encodeFrame 拒绝超限 payload
    bool threw = false;
    try {
        std::vector<uint8_t> huge(kMaxPayloadLen + 1, 0);
        (void)encodeFrame(MessageType::Request, MessageCode::Ping, 0, 1, huge);
    } catch (const std::invalid_argument&) {
        threw = true;
    }
    CHECK(threw);
}

void testFrameBoundaryMaxPayload() {
    std::vector<uint8_t> maxPayload(kMaxPayloadLen, 0x5A);
    const std::vector<uint8_t> wire = encodeFrame(
        MessageType::Request, MessageCode::GetParam, 0, 99, maxPayload);
    CHECK(wire.size() == kMaxPacketSize);

    Frame decoded;
    std::string err;
    CHECK(decodeFrame(wire.data(), wire.size(), decoded, &err));
    CHECK(decoded.header.payloadLen == kMaxPayloadLen);
    CHECK(decoded.payload == maxPayload);
}

void testStreamDecoderSplitAndCoalesced() {
    Frame ping;
    ping.header.version = kProtocolVersion;
    ping.header.type = MessageType::Request;
    ping.header.code = MessageCode::Ping;
    ping.header.status = 0;
    ping.header.seq = 1;
    ping.header.payloadLen = 0;
    const std::vector<uint8_t> wirePing = encodeFrame(ping);

    TlvBuilder payload;
    payload.addU16(tag::kParamId, toWire(ParamId::Exposure));
    payload.addI32(tag::kParamValue, -5);
    const std::vector<uint8_t> wireResp = encodeFrame(
        MessageType::Response, MessageCode::GetParam,
        toWire(StatusCode::Ok), 2, payload.bytes());

    // 1) 逐字节输入
    FrameStreamDecoder decoder;
    Frame out;
    std::string err;
    for (size_t i = 0; i + 1 < wirePing.size(); ++i) {
        decoder.append(&wirePing[i], 1);
        CHECK(decoder.next(out, &err) == FrameStreamDecoder::kNeedMore);
    }
    decoder.append(&wirePing.back(), 1);
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kFrameReady);
    CHECK(out.header.code == MessageCode::Ping);
    CHECK(out.header.seq == 1);
    CHECK(out.payload.empty());
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kNeedMore);
    CHECK(decoder.bufferedBytes() == 0);

    // 2) 两帧粘连在一次 append 中
    decoder.reset();
    std::vector<uint8_t> both = wirePing;
    both.insert(both.end(), wireResp.begin(), wireResp.end());
    decoder.append(both.data(), both.size());

    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kFrameReady);
    CHECK(out.header.code == MessageCode::Ping);
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kFrameReady);
    CHECK(out.header.type == MessageType::Response);
    CHECK(out.header.code == MessageCode::GetParam);
    CHECK(out.header.status == toWire(StatusCode::Ok));
    CHECK(out.header.seq == 2);
    CHECK(out.payload == payload.bytes());
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kNeedMore);

    // 3) 半帧 + reset
    decoder.reset();
    decoder.append(wireResp.data(), wireResp.size() / 2);
    CHECK(decoder.bufferedBytes() == wireResp.size() / 2);
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kNeedMore);
    decoder.reset();
    CHECK(decoder.bufferedBytes() == 0);
    decoder.append(wireResp.data(), wireResp.size());
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kFrameReady);

    // 4) 流式 CRC 错误
    std::vector<uint8_t> bad = wireResp;
    bad.back() ^= 0xFF;
    decoder.reset();
    decoder.append(bad.data(), bad.size());
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kError);
    CHECK(err.find("CRC") != std::string::npos);
    decoder.reset();

    // 5) 未知命令号：解码层不拒绝（由业务层回 UNKNOWN_COMMAND）
    TlvBuilder dummy;
    (void)dummy;
    const std::vector<uint8_t> unknown = encodeFrame(
        MessageType::Request, static_cast<MessageCode>(0x00FF), 0, 3, {});
    decoder.append(unknown.data(), unknown.size());
    CHECK(decoder.next(out, &err) == FrameStreamDecoder::kFrameReady);
    CHECK(toWire(out.header.code) == 0x00FFu);
}

} // namespace

int main() {
    testCrc32();
    testTlvScalars();
    testTlvContainerAndUnknownTag();
    testTlvMalformed();
    testFrameLayoutAndRoundtrip();
    testFrameErrors();
    testFrameBoundaryMaxPayload();
    testStreamDecoderSplitAndCoalesced();

    std::cout << "protocol tests: " << (g_checks - g_failures)
              << "/" << g_checks << " checks passed" << std::endl;
    if (g_failures != 0) {
        std::cerr << g_failures << " check(s) failed" << std::endl;
        return 1;
    }
    return 0;
}
