#include "rtsp_pusher.h"

#include <iostream>

extern "C" {
#include <libavformat/avformat.h>
#include <libavcodec/avcodec.h>
}

RtspPusher::RtspPusher() = default;

RtspPusher::~RtspPusher() {
    close();
}

bool RtspPusher::init(const std::string& url, int width, int height, int fps,
                      AVCodecContext* codecCtx) {
    close();

    // 1. 分配输出上下文，格式设为 RTSP
    int ret = avformat_alloc_output_context2(&m_fmtCtx, nullptr, "rtsp", url.c_str());
    if (ret < 0 || !m_fmtCtx) {
        std::cerr << "[Pusher] 分配输出上下文失败，是否支持 RTSP 输出？" << std::endl;
        return false;
    }

    // 2. 创建视频流
    m_stream = avformat_new_stream(m_fmtCtx, nullptr);
    if (!m_stream) {
        std::cerr << "[Pusher] 创建流失败" << std::endl;
        close();
        return false;
    }

    // 3. 从编码器上下文拷贝编解码参数（关键：包含 SPS/PPS 等 extradata）
    avcodec_parameters_from_context(m_stream->codecpar, codecCtx);
    m_stream->time_base = {1, fps};

    // 4. 打开网络输出（连接 RTSP 服务器）
    if (!(m_fmtCtx->oformat->flags & AVFMT_NOFILE)) {
        ret = avio_open(&m_fmtCtx->pb, url.c_str(), AVIO_FLAG_WRITE);
        if (ret < 0) {
            std::cerr << "[Pusher] 打开输出 URL 失败: " << url << std::endl;
            close();
            return false;
        }
    }

    // 5. 写封装头
    ret = avformat_write_header(m_fmtCtx, nullptr);
    if (ret < 0) {
        std::cerr << "[Pusher] 写封装头失败" << std::endl;
        close();
        return false;
    }

    m_opened = true;
    std::cout << "[Pusher] RTSP 推流已建立: " << url << std::endl;
    return true;
}

bool RtspPusher::writePacket(const uint8_t* data, int size) {
    if (!m_opened || !m_fmtCtx) return false;

    // 把 H.264 裸流包成 AVPacket，写入
    AVPacket pkt;
    av_init_packet(&pkt);
    pkt.data = const_cast<uint8_t*>(data);
    pkt.size = size;
    pkt.stream_index = m_stream->index;

    int ret = av_interleaved_write_frame(m_fmtCtx, &pkt);
    return ret >= 0;
}

void RtspPusher::close() {
    if (m_fmtCtx) {
        if (m_opened) {
            av_write_trailer(m_fmtCtx); // 写封装尾
        }
        if (m_fmtCtx->pb) {
            avio_closep(&m_fmtCtx->pb);
        }
        avformat_free_context(m_fmtCtx);
        m_fmtCtx = nullptr;
    }
    m_stream = nullptr;
    m_opened = false;
}
