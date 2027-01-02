#include <chrono>
#include <cstdint>
#include <exception>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#include "client/camera_client.h"
#include "protocol/protocol.h"
#include "protocol/tlv.h"

using namespace lcsp;

namespace {

const char* statusName(uint16_t status) {
    switch (status) {
        case 0x0000: return "OK";
        case 0x0001: return "INVALID_ARGUMENT";
        case 0x0002: return "UNKNOWN_COMMAND";
        case 0x0003: return "UNSUPPORTED";
        case 0x0004: return "INVALID_STATE";
        case 0x0005: return "BUSY";
        case 0x0006: return "NOT_FOUND";
        case 0x0100: return "INTERNAL_ERROR";
        case 0x0101: return "IO_ERROR";
        case 0x0102: return "RESOURCE_ERROR";
        default: return "UNKNOWN_STATUS";
    }
}

const char* streamStateName(uint8_t state) {
    switch (state) {
        case 0: return "IDLE";
        case 1: return "STARTING";
        case 2: return "STREAMING";
        case 3: return "STOPPING";
        case 4: return "ERROR";
        default: return "UNKNOWN_STATE";
    }
}

std::string getErrorText(const Frame& frame) {
    std::vector<TlvView> tlvs;
    if (!parseTlvs(frame.payload.empty() ? nullptr : frame.payload.data(),
                   frame.payload.size(), tlvs, nullptr)) {
        return "";
    }
    const TlvView* v = findTlv(tlvs, tag::kErrorText);
    std::string text;
    if (v && readString(*v, text)) {
        return text;
    }
    return "";
}

bool isOk(const Frame& response, const char* action) {
    const uint16_t status = response.header.status;
    if (status != toWire(StatusCode::Ok)) {
        std::string detail = getErrorText(response);
        std::cerr << action << " failed: " << statusName(status)
                  << " (0x" << std::hex << status << std::dec << ")";
        if (!detail.empty()) {
            std::cerr << " - " << detail;
        }
        std::cerr << std::endl;
        return false;
    }
    return true;
}

bool doRequest(CameraClient& client, MessageCode code,
               const std::vector<uint8_t>& payload, Frame& response) {
    std::string error;
    if (!client.request(code, payload, response, 3000, &error)) {
        std::cerr << "request failed: " << error << std::endl;
        return false;
    }
    return true;
}

void printUsage(const char* program) {
    std::cerr << "用法: " << program << " <host> <port> <command> [args]\n"
              << "命令:\n"
              << "  ping\n"
              << "  info\n"
              << "  caps\n"
              << "  status\n"
              << "  config <width> <height> <fps> <bitrate_bps>\n"
              << "  start\n"
              << "  stop\n"
              << "  get <param_id>\n"
              << "  set <param_id> <value>\n"
              << "  watch [seconds]       监听并打印服务端事件（默认 10 秒）\n";
}

void printEvent(const Frame& frame) {
    if (frame.header.type != MessageType::Event) {
        return;
    }
    std::vector<TlvView> tlvs;
    if (!parseTlvs(frame.payload.empty() ? nullptr : frame.payload.data(),
                   frame.payload.size(), tlvs, nullptr)) {
        std::cout << "[EVENT] malformed payload" << std::endl;
        return;
    }
    switch (frame.header.code) {
        case MessageCode::EventStreamState: {
            uint8_t state = 255;
            std::string url, error;
            const TlvView* v = findTlv(tlvs, tag::kState);
            if (v) readU8(*v, state);
            v = findTlv(tlvs, tag::kStreamUrl);
            if (v) readString(*v, url);
            v = findTlv(tlvs, tag::kStreamError);
            if (v) readString(*v, error);
            std::cout << "[EVENT] stream_state=" << streamStateName(state)
                      << " url=" << (url.empty() ? "(none)" : url);
            if (!error.empty()) std::cout << " error=" << error;
            std::cout << std::endl;
            break;
        }
        case MessageCode::EventStreamStats: {
            uint64_t frames = 0, dropped = 0, reconnect = 0, queueDrops = 0;
            uint16_t fpsX100 = 0;
            uint32_t encodeMsX100 = 0, encodeP95MsX100 = 0, encodeP99MsX100 = 0,
                     encodeMaxMsX100 = 0;
            const TlvView* v = findTlv(tlvs, tag::kFrameCount);
            if (v) readU64(*v, frames);
            v = findTlv(tlvs, tag::kDropCount);
            if (v) readU64(*v, dropped);
            v = findTlv(tlvs, tag::kActualFpsX100);
            if (v) readU16(*v, fpsX100);
            v = findTlv(tlvs, tag::kReconnectCount);
            if (v) readU64(*v, reconnect);
            v = findTlv(tlvs, tag::kQueueDropCount);
            if (v) readU64(*v, queueDrops);
            v = findTlv(tlvs, tag::kEncodeMsX100);
            if (v) readU32(*v, encodeMsX100);
            v = findTlv(tlvs, tag::kEncodeP95MsX100);
            if (v) readU32(*v, encodeP95MsX100);
            v = findTlv(tlvs, tag::kEncodeP99MsX100);
            if (v) readU32(*v, encodeP99MsX100);
            v = findTlv(tlvs, tag::kEncodeMaxMsX100);
            if (v) readU32(*v, encodeMaxMsX100);
            std::cout << "[EVENT] stats frames=" << frames
                      << " dropped=" << dropped
                      << " actual_fps=" << (fpsX100 / 100.0)
                      << " reconnect=" << reconnect
                      << " queue_drops=" << queueDrops
                      << " encode_ms=" << (encodeMsX100 / 100.0)
                      << " encode_p95_ms=" << (encodeP95MsX100 / 100.0)
                      << " encode_p99_ms=" << (encodeP99MsX100 / 100.0)
                      << " encode_max_ms=" << (encodeMaxMsX100 / 100.0) << std::endl;
            break;
        }
        case MessageCode::EventParamChanged: {
            uint16_t paramId = 0;
            int32_t value = 0;
            const TlvView* v = findTlv(tlvs, tag::kParamId);
            if (v) readU16(*v, paramId);
            v = findTlv(tlvs, tag::kParamValue);
            if (v) readI32(*v, value);
            std::cout << "[EVENT] param_changed id=" << paramId
                      << " value=" << value << std::endl;
            break;
        }
        default:
            std::cout << "[EVENT] code=0x" << std::hex
                      << toWire(frame.header.code) << std::dec << std::endl;
            break;
    }
}

bool cmdWatch(CameraClient& client, int argc, char** argv) {
    int seconds = 10;
    if (argc >= 5) {
        seconds = std::stoi(argv[4]);
    }
    if (seconds <= 0) {
        std::cerr << "invalid watch duration" << std::endl;
        return false;
    }
    client.setEventCallback(printEvent);
    std::cout << "watching events for " << seconds << "s (Ctrl+C to exit)..." << std::endl;
    for (int i = 0; i < seconds * 10; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    return true;
}

bool cmdPing(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::Ping, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "PING")) {
        return false;
    }
    std::cout << "PONG" << std::endl;
    return true;
}

bool cmdInfo(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::GetDeviceInfo, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "GET_DEVICE_INFO")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    if (!parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
                   resp.payload.size(), tlvs, nullptr)) {
        std::cerr << "malformed TLV response" << std::endl;
        return false;
    }
    std::string model, firmware, serial;
    uint16_t apiVersion = 0;
    const TlvView* v = findTlv(tlvs, tag::kModel);
    if (v) readString(*v, model);
    v = findTlv(tlvs, tag::kFirmware);
    if (v) readString(*v, firmware);
    v = findTlv(tlvs, tag::kSerial);
    if (v) readString(*v, serial);
    v = findTlv(tlvs, tag::kApiVersion);
    if (v) readU16(*v, apiVersion);
    std::cout << "model=" << model << " firmware=" << firmware
              << " serial=" << serial << " api=" << apiVersion << std::endl;
    return true;
}

bool cmdCaps(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::GetParamCapabilities, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "GET_PARAM_CAPABILITIES")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    if (!parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
                   resp.payload.size(), tlvs, nullptr)) {
        std::cerr << "malformed TLV response" << std::endl;
        return false;
    }
    bool any = false;
    for (size_t i = 0; i < tlvs.size(); ++i) {
        if (tlvs[i].tag != tag::kParamDesc) {
            continue;
        }
        any = true;
        std::vector<TlvView> child;
        if (!parseTlvs(tlvs[i].value, tlvs[i].length, child, nullptr)) {
            continue;
        }
        uint16_t id = 0;
        std::string name;
        int32_t minv = 0, maxv = 0, step = 0, def = 0;
        const TlvView* t = findTlv(child, tag::kParamId);
        if (t) readU16(*t, id);
        t = findTlv(child, tag::kParamName);
        if (t) readString(*t, name);
        t = findTlv(child, tag::kParamMin);
        if (t) readI32(*t, minv);
        t = findTlv(child, tag::kParamMax);
        if (t) readI32(*t, maxv);
        t = findTlv(child, tag::kParamStep);
        if (t) readI32(*t, step);
        t = findTlv(child, tag::kParamDefault);
        if (t) readI32(*t, def);
        std::cout << "param id=0x" << std::hex << id << std::dec
                  << " name=" << name << " min=" << minv << " max=" << maxv
                  << " step=" << step << " default=" << def << std::endl;
    }
    if (!any) {
        std::cout << "(no parameters advertised)" << std::endl;
    }
    return true;
}

bool cmdStatus(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::GetStreamStatus, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "GET_STREAM_STATUS")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    if (!parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
                   resp.payload.size(), tlvs, nullptr)) {
        std::cerr << "malformed TLV response" << std::endl;
        return false;
    }
    uint8_t state = 255;
    std::string url, codec, streamError;
    uint16_t width = 0, height = 0, fps = 0, fpsX100 = 0;
    uint32_t bitrate = 0, encodeMsX100 = 0, encodeP95MsX100 = 0,
             encodeP99MsX100 = 0, encodeMaxMsX100 = 0;
    uint64_t frames = 0, dropped = 0, reconnect = 0, reconnectAttempts = 0,
             queueDrops = 0;
    const TlvView* v = findTlv(tlvs, tag::kState);
    if (v) readU8(*v, state);
    v = findTlv(tlvs, tag::kStreamUrl);
    if (v) readString(*v, url);
    v = findTlv(tlvs, tag::kWidth);
    if (v) readU16(*v, width);
    v = findTlv(tlvs, tag::kHeight);
    if (v) readU16(*v, height);
    v = findTlv(tlvs, tag::kFps);
    if (v) readU16(*v, fps);
    v = findTlv(tlvs, tag::kBitrate);
    if (v) readU32(*v, bitrate);
    v = findTlv(tlvs, tag::kCodec);
    if (v) readString(*v, codec);
    v = findTlv(tlvs, tag::kFrameCount);
    if (v) readU64(*v, frames);
    v = findTlv(tlvs, tag::kDropCount);
    if (v) readU64(*v, dropped);
    v = findTlv(tlvs, tag::kActualFpsX100);
    if (v) readU16(*v, fpsX100);
    v = findTlv(tlvs, tag::kReconnectCount);
    if (v) readU64(*v, reconnect);
    v = findTlv(tlvs, tag::kReconnectAttempts);
    if (v) readU64(*v, reconnectAttempts);
    v = findTlv(tlvs, tag::kQueueDropCount);
    if (v) readU64(*v, queueDrops);
    v = findTlv(tlvs, tag::kEncodeMsX100);
    if (v) readU32(*v, encodeMsX100);
    v = findTlv(tlvs, tag::kEncodeP95MsX100);
    if (v) readU32(*v, encodeP95MsX100);
    v = findTlv(tlvs, tag::kEncodeP99MsX100);
    if (v) readU32(*v, encodeP99MsX100);
    v = findTlv(tlvs, tag::kEncodeMaxMsX100);
    if (v) readU32(*v, encodeMaxMsX100);
    v = findTlv(tlvs, tag::kStreamError);
    if (v) readString(*v, streamError);

    std::cout << "state=" << streamStateName(state)
              << " url=" << (url.empty() ? "(none)" : url)
              << " " << width << "x" << height << " fps=" << fps
              << " bitrate=" << bitrate << " codec=" << codec
              << " frames=" << frames << " dropped=" << dropped
              << " actual_fps=" << (fpsX100 / 100.0)
              << " reconnect=" << reconnect
              << " reconnect_attempts=" << reconnectAttempts
              << " queue_drops=" << queueDrops
              << " encode_ms=" << (encodeMsX100 / 100.0)
              << " encode_p95_ms=" << (encodeP95MsX100 / 100.0)
              << " encode_p99_ms=" << (encodeP99MsX100 / 100.0)
              << " encode_max_ms=" << (encodeMaxMsX100 / 100.0) << std::endl;
    if (!streamError.empty()) {
        std::cout << "stream_error=" << streamError << std::endl;
    }
    return true;
}

bool cmdConfig(CameraClient& client, int argc, char** argv) {
    if (argc < 8) {
        printUsage(argv[0]);
        return false;
    }
    unsigned long width = std::stoul(argv[4]);
    unsigned long height = std::stoul(argv[5]);
    unsigned long fps = std::stoul(argv[6]);
    unsigned long bitrate = std::stoul(argv[7]);

    TlvBuilder b;
    b.addU16(tag::kWidth, static_cast<uint16_t>(width));
    b.addU16(tag::kHeight, static_cast<uint16_t>(height));
    b.addU16(tag::kFps, static_cast<uint16_t>(fps));
    b.addU32(tag::kBitrate, static_cast<uint32_t>(bitrate));

    Frame resp;
    if (!doRequest(client, MessageCode::StreamConfigure, b.bytes(), resp)) {
        return false;
    }
    if (!isOk(resp, "STREAM_CONFIGURE")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    if (parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
                  resp.payload.size(), tlvs, nullptr)) {
        uint16_t w = 0, h = 0, f = 0;
        uint32_t br = 0;
        const TlvView* v = findTlv(tlvs, tag::kWidth);
        if (v) readU16(*v, w);
        v = findTlv(tlvs, tag::kHeight);
        if (v) readU16(*v, h);
        v = findTlv(tlvs, tag::kFps);
        if (v) readU16(*v, f);
        v = findTlv(tlvs, tag::kBitrate);
        if (v) readU32(*v, br);
        std::cout << "configured " << w << "x" << h << " fps=" << f
                  << " bitrate=" << br << std::endl;
    }
    return true;
}

bool cmdStart(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::StreamStart, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "STREAM_START")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    if (!parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
                   resp.payload.size(), tlvs, nullptr)) {
        std::cerr << "malformed TLV response" << std::endl;
        return false;
    }
    std::string url;
    uint8_t state = 0;
    const TlvView* v = findTlv(tlvs, tag::kStreamUrl);
    if (v) readString(*v, url);
    v = findTlv(tlvs, tag::kState);
    if (v) readU8(*v, state);
    std::cout << "stream started: state=" << streamStateName(state)
              << " url=" << (url.empty() ? "(none)" : url) << std::endl;
    return true;
}

bool cmdStop(CameraClient& client) {
    Frame resp;
    if (!doRequest(client, MessageCode::StreamStop, std::vector<uint8_t>(), resp)) {
        return false;
    }
    if (!isOk(resp, "STREAM_STOP")) {
        return false;
    }
    std::cout << "stream stopped" << std::endl;
    return true;
}

bool cmdGetParam(CameraClient& client, int argc, char** argv) {
    if (argc < 5) {
        printUsage(argv[0]);
        return false;
    }
    unsigned long id = std::stoul(argv[4]);
    TlvBuilder b;
    b.addU16(tag::kParamId, static_cast<uint16_t>(id));
    Frame resp;
    if (!doRequest(client, MessageCode::GetParam, b.bytes(), resp)) {
        return false;
    }
    if (!isOk(resp, "GET_PARAM")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
              resp.payload.size(), tlvs, nullptr);
    int32_t value = 0;
    const TlvView* v = findTlv(tlvs, tag::kParamValue);
    if (v) readI32(*v, value);
    std::cout << "param " << id << " = " << value << std::endl;
    return true;
}

bool cmdSetParam(CameraClient& client, int argc, char** argv) {
    if (argc < 6) {
        printUsage(argv[0]);
        return false;
    }
    unsigned long id = std::stoul(argv[4]);
    long value = std::stol(argv[5]);
    TlvBuilder b;
    b.addU16(tag::kParamId, static_cast<uint16_t>(id));
    b.addI32(tag::kParamValue, static_cast<int32_t>(value));
    Frame resp;
    if (!doRequest(client, MessageCode::SetParam, b.bytes(), resp)) {
        return false;
    }
    if (!isOk(resp, "SET_PARAM")) {
        return false;
    }
    std::vector<TlvView> tlvs;
    parseTlvs(resp.payload.empty() ? nullptr : resp.payload.data(),
              resp.payload.size(), tlvs, nullptr);
    int32_t effective = 0;
    const TlvView* v = findTlv(tlvs, tag::kParamValue);
    if (v) readI32(*v, effective);
    std::cout << "param " << id << " set to " << effective << std::endl;
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) {
        printUsage(argv[0]);
        return 1;
    }

    try {
        const std::string host = argv[1];
        const unsigned long port = std::stoul(argv[2]);
        if (port == 0 || port > 65535) {
            std::cerr << "invalid port" << std::endl;
            return 1;
        }
        const std::string command = argv[3];

        CameraClient client(host, static_cast<uint16_t>(port));
        std::string error;
        if (!client.connect(&error)) {
            std::cerr << "connect failed: " << error << std::endl;
            return 1;
        }

        bool ok = false;
        if (command == "ping") {
            ok = cmdPing(client);
        } else if (command == "info") {
            ok = cmdInfo(client);
        } else if (command == "caps") {
            ok = cmdCaps(client);
        } else if (command == "status") {
            ok = cmdStatus(client);
        } else if (command == "config") {
            ok = cmdConfig(client, argc, argv);
        } else if (command == "start") {
            ok = cmdStart(client);
        } else if (command == "stop") {
            ok = cmdStop(client);
        } else if (command == "get") {
            ok = cmdGetParam(client, argc, argv);
        } else if (command == "set") {
            ok = cmdSetParam(client, argc, argv);
        } else if (command == "watch") {
            ok = cmdWatch(client, argc, argv);
        } else {
            printUsage(argv[0]);
            return 1;
        }
        return ok ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << std::endl;
        return 1;
    }
}
