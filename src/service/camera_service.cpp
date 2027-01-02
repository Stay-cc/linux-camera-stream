#include "service/camera_service.h"

#include <cerrno>
#include <cstring>
#include <string>
#include <vector>

#include <linux/videodev2.h>

#include "camera_capture.h"
#include "capture_pipeline.h"
#include "protocol/tlv.h"
#include "rtsp/rtsp_server.h"

namespace lcsp {

namespace {

Frame makeResponse(const Frame& request, StatusCode status) {
    Frame resp;
    resp.header.version = kProtocolVersion;
    resp.header.type = MessageType::Response;
    resp.header.code = request.header.code;
    resp.header.status = toWire(status);
    resp.header.seq = request.header.seq;
    resp.header.payloadLen = 0;
    return resp;
}

Frame makeError(const Frame& request, StatusCode status, const std::string& message) {
    Frame resp = makeResponse(request, status);
    TlvBuilder b;
    b.addString(tag::kErrorText, message);
    resp.payload = b.bytes();
    resp.header.payloadLen = static_cast<uint32_t>(resp.payload.size());
    return resp;
}

Frame makeOk(const Frame& request, const TlvBuilder& payload) {
    Frame resp = makeResponse(request, StatusCode::Ok);
    resp.payload = payload.bytes();
    resp.header.payloadLen = static_cast<uint32_t>(resp.payload.size());
    return resp;
}

Frame makeEvent(MessageCode code, const TlvBuilder& payload) {
    Frame ev;
    ev.header.version = kProtocolVersion;
    ev.header.type = MessageType::Event;
    ev.header.code = code;
    ev.header.status = 0;
    ev.header.seq = 0; // EVENT 的 seq 由服务端每个连接分配
    ev.payload = payload.bytes();
    ev.header.payloadLen = static_cast<uint32_t>(ev.payload.size());
    return ev;
}

bool parseRequestTlvs(const Frame& request, std::vector<TlvView>& tlvs, std::string* error) {
    const uint8_t* data = request.payload.empty() ? nullptr : request.payload.data();
    return parseTlvs(data, request.payload.size(), tlvs, error);
}

bool getU16(const std::vector<TlvView>& tlvs, uint16_t tagValue, uint16_t& out) {
    const TlvView* v = findTlv(tlvs, tagValue);
    return v != nullptr && readU16(*v, out);
}

bool getU32(const std::vector<TlvView>& tlvs, uint16_t tagValue, uint32_t& out) {
    const TlvView* v = findTlv(tlvs, tagValue);
    return v != nullptr && readU32(*v, out);
}

bool getI32(const std::vector<TlvView>& tlvs, uint16_t tagValue, int32_t& out) {
    const TlvView* v = findTlv(tlvs, tagValue);
    return v != nullptr && readI32(*v, out);
}

bool isKnownParamId(uint16_t id) {
    return id == toWire(ParamId::Exposure) ||
           id == toWire(ParamId::Gain) ||
           id == toWire(ParamId::Brightness);
}

const char* canonicalParamName(ParamId id) {
    switch (id) {
        case ParamId::Exposure:   return "exposure";
        case ParamId::Gain:       return "gain";
        case ParamId::Brightness: return "brightness";
    }
    return "";
}

void candidateCids(ParamId id, std::vector<uint32_t>& out) {
    out.clear();
    switch (id) {
        case ParamId::Exposure:
            out.push_back(static_cast<uint32_t>(V4L2_CID_EXPOSURE_ABSOLUTE));
            out.push_back(static_cast<uint32_t>(V4L2_CID_EXPOSURE));
            break;
        case ParamId::Gain:
            out.push_back(static_cast<uint32_t>(V4L2_CID_GAIN));
            break;
        case ParamId::Brightness:
            out.push_back(static_cast<uint32_t>(V4L2_CID_BRIGHTNESS));
            break;
    }
}

bool queryControlAny(CapturePipeline* pipeline, CameraCapture* probe,
                     uint32_t cid, ControlInfo& info, int* error) {
    if (pipeline) {
        return pipeline->queryControl(cid, info, error);
    }
    if (probe) {
        return probe->queryControl(cid, info, error);
    }
    if (error) *error = ENODEV;
    return false;
}

bool resolveParamControl(CapturePipeline* pipeline, CameraCapture* probe,
                         ParamId id, uint32_t& cidOut, ControlInfo& info, int* error) {
    std::vector<uint32_t> cids;
    candidateCids(id, cids);
    int lastError = ENOTSUP;
    for (size_t i = 0; i < cids.size(); ++i) {
        int err = 0;
        ControlInfo candidate;
        if (queryControlAny(pipeline, probe, cids[i], candidate, &err)) {
            cidOut = cids[i];
            info = candidate;
            if (error) *error = 0;
            return true;
        }
        lastError = err;
    }
    if (error) *error = lastError;
    return false;
}

StatusCode mapControlError(int err) {
    switch (err) {
        case EINVAL: return StatusCode::InvalidArgument;
        case EBUSY:  return StatusCode::Busy;
        case ENOTTY:
        case ENODEV:
        case ENOTSUP: return StatusCode::Unsupported;
        default: return StatusCode::IoError;
    }
}

std::string controlErrorText(const char* prefix, int err) {
    return std::string(prefix) + ": " + std::strerror(err);
}

uint32_t msToX100(double ms) {
    if (ms <= 0.0) {
        return 0;
    }
    double value = ms * 100.0 + 0.5;
    if (value > 4294967295.0) {
        value = 4294967295.0;
    }
    return static_cast<uint32_t>(value);
}

bool validateStreamConfig(uint16_t width, uint16_t height, uint16_t fps,
                          uint32_t bitrate, std::string& error) {
    if (width < 16 || width > 4096 || (width % 2) != 0) {
        error = "invalid width (must be even and in [16, 4096])";
        return false;
    }
    if (height < 16 || height > 4096 || (height % 2) != 0) {
        error = "invalid height (must be even and in [16, 4096])";
        return false;
    }
    if (fps < 1 || fps > 120) {
        error = "invalid fps (must be in [1, 120])";
        return false;
    }
    if (bitrate < 10000u || bitrate > 50000000u) {
        error = "invalid bitrate (must be in [10000, 50000000] bps)";
        return false;
    }
    return true;
}

} // namespace

CameraService::CameraService(const StreamConfig& config, const DeviceInfo& device)
    : m_config(config), m_device(device) {}

CameraService::~CameraService() {
    std::lock_guard<std::mutex> lock(m_mutex);
    stopPipelineLocked();
}

Frame CameraService::handleRequest(const Frame& request) {
    std::vector<Frame> events;
    Frame response;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        response = handleRequestLocked(request, events);
    }

    std::function<void(const Frame&)> callback;
    {
        std::lock_guard<std::mutex> lock(m_eventMutex);
        callback = m_eventCallback;
    }
    if (callback) {
        for (size_t i = 0; i < events.size(); ++i) {
            callback(events[i]);
        }
    }
    return response;
}

void CameraService::setEventCallback(const std::function<void(const Frame&)>& callback) {
    std::lock_guard<std::mutex> lock(m_eventMutex);
    m_eventCallback = callback;
}

bool CameraService::buildStatsEvent(Frame& out) {
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_state != StreamState::Streaming || !m_pipeline) {
        return false;
    }
    TlvBuilder b;
    b.addU64(tag::kFrameCount, m_pipeline->totalFrames());
    b.addU64(tag::kDropCount, m_pipeline->droppedFrames());
    b.addU16(tag::kActualFpsX100, m_pipeline->actualFpsX100());
    b.addU64(tag::kReconnectCount, m_pipeline->reconnectCount());
    b.addU64(tag::kReconnectAttempts, m_pipeline->reconnectAttempts());
    b.addU64(tag::kQueueDropCount, m_pipeline->queueDroppedFrames());
    b.addU32(tag::kEncodeMsX100, msToX100(m_pipeline->encodeAvgMs()));
    b.addU32(tag::kEncodeP95MsX100, msToX100(m_pipeline->encodeP95Ms()));
    b.addU32(tag::kEncodeP99MsX100, msToX100(m_pipeline->encodeP99Ms()));
    b.addU32(tag::kEncodeMaxMsX100, msToX100(m_pipeline->encodeMaxMs()));
    out = makeEvent(MessageCode::EventStreamStats, b);
    return true;
}

StreamState CameraService::state() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_state;
}

StreamConfig CameraService::config() const {
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_config;
}

void CameraService::stopPipelineLocked() {
    if (m_pipeline) {
        m_lastFrames = m_pipeline->totalFrames();
        m_lastDropped = m_pipeline->droppedFrames();
        m_lastFpsX100 = 0;

        m_pipeline->stop();
        m_pipeline->join();
        m_pipeline.reset();
    }
    if (m_rtspServer) {
        m_rtspServer->stop();
        m_rtspServer.reset();
    }
}

void CameraService::cleanupPipelineLocked() {
    stopPipelineLocked();
    m_state = StreamState::Idle;
    m_streamUrl.clear();
    m_lastError.clear();
}

Frame CameraService::handleRequestLocked(const Frame& request, std::vector<Frame>& events) {
    if (request.header.type != MessageType::Request) {
        return makeError(request, StatusCode::InvalidArgument,
                         "only REQUEST frames can be handled");
    }

    std::vector<TlvView> tlvs;
    std::string parseError;
    if (!parseRequestTlvs(request, tlvs, &parseError)) {
        return makeError(request, StatusCode::InvalidArgument,
                         "malformed TLV payload: " + parseError);
    }

    switch (request.header.code) {
        case MessageCode::Ping: {
            return makeResponse(request, StatusCode::Ok);
        }

        case MessageCode::GetDeviceInfo: {
            TlvBuilder b;
            b.addString(tag::kModel, m_device.model);
            b.addString(tag::kFirmware, m_device.firmware);
            b.addString(tag::kSerial, m_device.serial);
            b.addU16(tag::kApiVersion, 1);
            return makeOk(request, b);
        }

        case MessageCode::GetParamCapabilities: {
            CameraCapture probe;
            CapturePipeline* pipeline = m_pipeline.get();
            CameraCapture* probePtr = nullptr;
            if (!pipeline) {
                int openErr = 0;
                if (!probe.openForControl(m_config.dev, &openErr)) {
                    // 设备当前不可访问时返回空能力列表，不阻塞服务基本命令
                    return makeOk(request, TlvBuilder());
                }
                probePtr = &probe;
            }

            const ParamId ids[] = {ParamId::Exposure, ParamId::Gain, ParamId::Brightness};
            TlvBuilder result;
            for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
                uint32_t cid = 0;
                ControlInfo info;
                int err = 0;
                if (!resolveParamControl(pipeline, probePtr, ids[i], cid, info, &err)) {
                    continue;
                }
                TlvBuilder desc;
                desc.addU16(tag::kParamId, toWire(ids[i]));
                desc.addString(tag::kParamName, canonicalParamName(ids[i]));
                desc.addI32(tag::kParamMin, info.minimum);
                desc.addI32(tag::kParamMax, info.maximum);
                desc.addI32(tag::kParamStep, info.step);
                desc.addI32(tag::kParamDefault, info.defaultValue);
                result.addContainer(tag::kParamDesc, desc);
            }
            return makeOk(request, result);
        }

        case MessageCode::GetParam: {
            uint16_t paramId = 0;
            if (!getU16(tlvs, tag::kParamId, paramId)) {
                return makeError(request, StatusCode::InvalidArgument,
                                 "missing PARAM_ID");
            }
            if (!isKnownParamId(paramId)) {
                return makeError(request, StatusCode::NotFound, "unknown PARAM_ID");
            }
            if (m_state != StreamState::Streaming || !m_pipeline) {
                return makeError(request, StatusCode::InvalidState,
                                 "STREAM_START is required before reading camera parameters");
            }

            uint32_t cid = 0;
            ControlInfo info;
            int err = 0;
            if (!resolveParamControl(m_pipeline.get(), nullptr,
                                     static_cast<ParamId>(paramId), cid, info, &err)) {
                return makeError(request, mapControlError(err),
                                 controlErrorText("failed to resolve control", err));
            }

            int32_t value = 0;
            if (!m_pipeline->getControl(cid, value, &err)) {
                return makeError(request, mapControlError(err),
                                 controlErrorText("failed to read control", err));
            }
            TlvBuilder b;
            b.addU16(tag::kParamId, paramId);
            b.addI32(tag::kParamValue, value);
            return makeOk(request, b);
        }

        case MessageCode::SetParam: {
            uint16_t paramId = 0;
            int32_t value = 0;
            if (!getU16(tlvs, tag::kParamId, paramId) ||
                !getI32(tlvs, tag::kParamValue, value)) {
                return makeError(request, StatusCode::InvalidArgument,
                                 "missing PARAM_ID or PARAM_VALUE");
            }
            if (!isKnownParamId(paramId)) {
                return makeError(request, StatusCode::NotFound, "unknown PARAM_ID");
            }
            if (m_state != StreamState::Streaming || !m_pipeline) {
                return makeError(request, StatusCode::InvalidState,
                                 "STREAM_START is required before setting camera parameters");
            }

            uint32_t cid = 0;
            ControlInfo info;
            int err = 0;
            if (!resolveParamControl(m_pipeline.get(), nullptr,
                                     static_cast<ParamId>(paramId), cid, info, &err)) {
                return makeError(request, mapControlError(err),
                                 controlErrorText("failed to resolve control", err));
            }
            if (info.readOnly) {
                return makeError(request, StatusCode::Unsupported,
                                 "parameter is read-only");
            }
            if (value < info.minimum || value > info.maximum) {
                return makeError(request, StatusCode::InvalidArgument,
                                 "parameter value out of range");
            }

            int32_t effective = value;
            if (!m_pipeline->setControl(cid, value, effective, &err)) {
                return makeError(request, mapControlError(err),
                                 controlErrorText("failed to set control", err));
            }

            TlvBuilder resp;
            resp.addU16(tag::kParamId, paramId);
            resp.addI32(tag::kParamValue, effective);

            TlvBuilder ev;
            ev.addU16(tag::kParamId, paramId);
            ev.addI32(tag::kParamValue, effective);
            events.push_back(makeEvent(MessageCode::EventParamChanged, ev));
            return makeOk(request, resp);
        }

        case MessageCode::GetStreamStatus: {
            uint64_t frames = m_lastFrames;
            uint64_t dropped = m_lastDropped;
            uint16_t fpsX100 = m_lastFpsX100;
            uint64_t reconnectCount = 0;
            uint64_t reconnectAttempts = 0;
            uint64_t queueDrops = 0;
            uint32_t encodeMsX100 = 0;
            uint32_t encodeP95MsX100 = 0;
            uint32_t encodeP99MsX100 = 0;
            uint32_t encodeMaxMsX100 = 0;
            if (m_pipeline) {
                frames = m_pipeline->totalFrames();
                dropped = m_pipeline->droppedFrames();
                fpsX100 = m_pipeline->actualFpsX100();
                reconnectCount = m_pipeline->reconnectCount();
                reconnectAttempts = m_pipeline->reconnectAttempts();
                queueDrops = m_pipeline->queueDroppedFrames();
                encodeMsX100 = msToX100(m_pipeline->encodeAvgMs());
                encodeP95MsX100 = msToX100(m_pipeline->encodeP95Ms());
                encodeP99MsX100 = msToX100(m_pipeline->encodeP99Ms());
                encodeMaxMsX100 = msToX100(m_pipeline->encodeMaxMs());
            }

            TlvBuilder b;
            b.addU8(tag::kState, toWire(m_state));
            b.addString(tag::kStreamUrl, m_streamUrl);
            b.addU16(tag::kWidth, static_cast<uint16_t>(m_config.width));
            b.addU16(tag::kHeight, static_cast<uint16_t>(m_config.height));
            b.addU16(tag::kFps, static_cast<uint16_t>(m_config.fps));
            b.addU32(tag::kBitrate, static_cast<uint32_t>(m_config.bitrate));
            b.addString(tag::kCodec, "H264");
            b.addU64(tag::kFrameCount, frames);
            b.addU64(tag::kDropCount, dropped);
            b.addU16(tag::kActualFpsX100, fpsX100);
            b.addU64(tag::kReconnectCount, reconnectCount);
            b.addU64(tag::kReconnectAttempts, reconnectAttempts);
            b.addU64(tag::kQueueDropCount, queueDrops);
            b.addU32(tag::kEncodeMsX100, encodeMsX100);
            b.addU32(tag::kEncodeP95MsX100, encodeP95MsX100);
            b.addU32(tag::kEncodeP99MsX100, encodeP99MsX100);
            b.addU32(tag::kEncodeMaxMsX100, encodeMaxMsX100);
            if (!m_lastError.empty()) {
                b.addString(tag::kStreamError, m_lastError);
            }
            return makeOk(request, b);
        }

        case MessageCode::StreamConfigure: {
            if (m_state != StreamState::Idle) {
                return makeError(request, StatusCode::InvalidState,
                                 "STREAM_CONFIGURE only allowed in IDLE state");
            }
            uint16_t width = 0, height = 0, fps = 0;
            uint32_t bitrate = 0;
            if (!getU16(tlvs, tag::kWidth, width) ||
                !getU16(tlvs, tag::kHeight, height) ||
                !getU16(tlvs, tag::kFps, fps) ||
                !getU32(tlvs, tag::kBitrate, bitrate)) {
                return makeError(request, StatusCode::InvalidArgument,
                                 "STREAM_CONFIGURE requires WIDTH, HEIGHT, FPS, BITRATE");
            }
            std::string error;
            if (!validateStreamConfig(width, height, fps, bitrate, error)) {
                return makeError(request, StatusCode::InvalidArgument, error);
            }
            // 校验全部通过后一次性提交，避免部分更新
            m_config.width = width;
            m_config.height = height;
            m_config.fps = fps;
            m_config.bitrate = static_cast<int>(bitrate);

            TlvBuilder b;
            b.addU16(tag::kWidth, width);
            b.addU16(tag::kHeight, height);
            b.addU16(tag::kFps, fps);
            b.addU32(tag::kBitrate, bitrate);
            return makeOk(request, b);
        }

        case MessageCode::StreamStart: {
            if (m_state == StreamState::Streaming) {
                TlvBuilder b;
                b.addString(tag::kStreamUrl, m_streamUrl);
                b.addU8(tag::kState, toWire(StreamState::Streaming));
                return makeOk(request, b);
            }
            if (m_state == StreamState::Starting || m_state == StreamState::Stopping) {
                return makeError(request, StatusCode::Busy, "stream state transition in progress");
            }
            if (m_state == StreamState::Error) {
                return makeError(request, StatusCode::InvalidState,
                                 "stream is in ERROR state; call STREAM_STOP to reset");
            }
            if (m_config.ringCapacity == 0) {
                return makeError(request, StatusCode::InvalidArgument,
                                 "ringCapacity must be greater than 0");
            }

            m_state = StreamState::Starting;

            // 内置 RTSP 服务端模式：未配置外部 rtspUrl 且 rtspPort > 0
            const bool useInternalRtsp = m_config.rtspUrl.empty() && m_config.rtspPort > 0;
            std::unique_ptr<RtspServer> rtspServer;
            if (useInternalRtsp) {
                rtspServer.reset(new RtspServer(static_cast<uint16_t>(m_config.rtspPort)));
                rtspServer->setFrameRate(m_config.fps);
                std::string rtspError;
                if (!rtspServer->start(&rtspError)) {
                    m_state = StreamState::Error;
                    m_lastError = "failed to start RTSP server: " + rtspError;

                    TlvBuilder ev;
                    ev.addU8(tag::kState, toWire(StreamState::Error));
                    ev.addString(tag::kStreamError, m_lastError);
                    events.push_back(makeEvent(MessageCode::EventStreamState, ev));
                    return makeError(request, StatusCode::IoError, m_lastError);
                }
            }

            std::unique_ptr<CapturePipeline> pipeline(new CapturePipeline(
                m_config.dev, m_config.width, m_config.height,
                m_config.ringCapacity, m_config.outFile,
                useInternalRtsp ? std::string() : m_config.rtspUrl,
                m_config.fps, m_config.bitrate, m_config.queueMode));

            if (useInternalRtsp) {
                RtspServer* rtspPtr = rtspServer.get();
                pipeline->setEncodedCallback(
                    [rtspPtr](const uint8_t* data, size_t size, uint32_t frameIndex) {
                        rtspPtr->onEncodedData(data, size, frameIndex);
                    });
            }

            if (!pipeline->start()) {
                pipeline.reset();
                if (rtspServer) {
                    rtspServer->stop();
                    rtspServer.reset();
                }
                m_state = StreamState::Error;
                m_lastError = "failed to start capture pipeline";

                TlvBuilder ev;
                ev.addU8(tag::kState, toWire(StreamState::Error));
                ev.addString(tag::kStreamError, m_lastError);
                events.push_back(makeEvent(MessageCode::EventStreamState, ev));
                return makeError(request, StatusCode::IoError, m_lastError);
            }

            m_pipeline = std::move(pipeline);
            m_rtspServer = std::move(rtspServer);
            if (useInternalRtsp) {
                m_streamUrl = "rtsp://" + m_config.rtspHost + ":" +
                              std::to_string(m_rtspServer->port()) + "/live";
            } else {
                m_streamUrl = m_config.rtspUrl;
            }
            m_lastFrames = 0;
            m_lastDropped = 0;
            m_lastFpsX100 = 0;
            m_lastError.clear();
            m_state = StreamState::Streaming;

            TlvBuilder resp;
            resp.addString(tag::kStreamUrl, m_streamUrl);
            resp.addU8(tag::kState, toWire(m_state));

            TlvBuilder ev;
            ev.addU8(tag::kState, toWire(StreamState::Streaming));
            ev.addString(tag::kStreamUrl, m_streamUrl);
            events.push_back(makeEvent(MessageCode::EventStreamState, ev));
            return makeOk(request, resp);
        }

        case MessageCode::StreamStop: {
            if (m_state == StreamState::Idle) {
                return makeResponse(request, StatusCode::Ok);
            }
            if (m_state == StreamState::Starting || m_state == StreamState::Stopping) {
                return makeError(request, StatusCode::Busy, "stream state transition in progress");
            }
            m_state = StreamState::Stopping;
            cleanupPipelineLocked();

            TlvBuilder ev;
            ev.addU8(tag::kState, toWire(StreamState::Idle));
            events.push_back(makeEvent(MessageCode::EventStreamState, ev));
            return makeResponse(request, StatusCode::Ok);
        }

        default:
            return makeError(request, StatusCode::UnknownCommand, "unknown command");
    }
}

} // namespace lcsp
