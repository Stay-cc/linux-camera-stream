#include "h264_encoder.h"

#include <iostream>
#include <cstring>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

H264Encoder::H264Encoder() = default;

H264Encoder::~H264Encoder() {
    close();
}

bool H264Encoder::init(int width, int height, int fps, int bitrate) {
    close();

    m_width = width;
    m_height = height;
    m_forceKeyFrame.store(false);

    // 1. 找到 H.264 编码器
    const AVCodec* codec = avcodec_find_encoder(AV_CODEC_ID_H264);
    if (!codec) {
        std::cerr << "[Encoder] 找不到 H.264 编码器（是否装了 libx264？）" << std::endl;
        return false;
    }

    // 2. 分配编码器上下文
    m_codecCtx = avcodec_alloc_context3(codec);
    if (!m_codecCtx) {
        std::cerr << "[Encoder] 分配编码器上下文失败" << std::endl;
        return false;
    }

    // 3. 设置编码参数
    m_codecCtx->width = width;
    m_codecCtx->height = height;
    m_codecCtx->time_base = {1, fps};      // 时间基 = 1/fps
    m_codecCtx->framerate = {fps, 1};
    m_codecCtx->bit_rate = bitrate;        // 目标码率
    m_codecCtx->gop_size = fps;            // GOP 大小 = 1 秒（每秒一个 I 帧）
    m_codecCtx->max_b_frames = 0;          // 实时推流关闭 B 帧：避免编码重排延迟，便于逐帧 RTP 时间戳
    m_codecCtx->pix_fmt = AV_PIX_FMT_YUV420P; // 编码器输入格式：YUV420P

    // 延迟/实时编码优化（可选）
    if (codec->id == AV_CODEC_ID_H264) {
        // "ultrafast" 预设：实时场景降低编码延迟
        av_opt_set(m_codecCtx->priv_data, "preset", "ultrafast", 0);
        av_opt_set(m_codecCtx->priv_data, "tune", "zerolatency", 0);
    }

    // 4. 打开编码器
    if (avcodec_open2(m_codecCtx, codec, nullptr) < 0) {
        std::cerr << "[Encoder] 打开编码器失败" << std::endl;
        close();
        return false;
    }

    // 5. 分配编码用的 AVFrame（YUV420P 格式）
    m_frame = av_frame_alloc();
    if (!m_frame) {
        std::cerr << "[Encoder] 分配 AVFrame 失败" << std::endl;
        close();
        return false;
    }
    m_frame->format = m_codecCtx->pix_fmt;
    m_frame->width = width;
    m_frame->height = height;
    if (av_frame_get_buffer(m_frame, 0) < 0) {
        std::cerr << "[Encoder] 分配帧缓冲失败" << std::endl;
        close();
        return false;
    }

    // 6. 初始化格式转换上下文：YUYV(422) -> YUV420P
    m_swsCtx = sws_getContext(width, height, AV_PIX_FMT_YUYV422,
                              width, height, AV_PIX_FMT_YUV420P,
                              SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!m_swsCtx) {
        std::cerr << "[Encoder] 初始化 sws_scale 失败" << std::endl;
        close();
        return false;
    }

    std::cout << "[Encoder] H.264 编码器初始化完成 "
              << width << "x" << height << " @" << fps << "fps, "
              << bitrate / 1000 << " kbps" << std::endl;
    return true;
}

bool H264Encoder::encode(const uint8_t* yuyv, int yuyvSize, std::vector<uint8_t>& out) {
    if (!m_codecCtx) return false;

    // 1. 格式转换：YUYV(422) -> YUV420P
    //    sws_scale 输入是 YUYV 的行数据，stride = width*2
    const uint8_t* srcSlice[1] = { yuyv };
    int srcStride[1] = { m_width * 2 };
    sws_scale(m_swsCtx, srcSlice, srcStride, 0, m_height,
              m_frame->data, m_frame->linesize);

    // 2. 设置时间戳与帧类型，并送帧给编码器
    //    重连后下一帧强制为 I 帧（IDR），避免客户端在断流后只能等下一个 GOP
    const bool forceKey = m_forceKeyFrame.exchange(false);
    m_frame->pict_type = forceKey ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    m_frame->pts = m_pts++;
    int ret = avcodec_send_frame(m_codecCtx, m_frame);
    if (ret < 0) {
        std::cerr << "[Encoder] avcodec_send_frame 失败" << std::endl;
        return false;
    }

    // 3. 接收编码后的数据包
    AVPacket* pkt = av_packet_alloc();
    while (ret >= 0) {
        ret = avcodec_receive_packet(m_codecCtx, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
            break; // 暂时没有数据或已结束
        }
        if (ret < 0) {
            std::cerr << "[Encoder] avcodec_receive_packet 失败" << std::endl;
            av_packet_free(&pkt);
            return false;
        }
        // 追加 H.264 裸流数据
        out.insert(out.end(), pkt->data, pkt->data + pkt->size);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return true;
}

bool H264Encoder::flush(std::vector<uint8_t>& out) {
    if (!m_codecCtx) return false;

    // 送 NULL 帧表示结束，让编码器吐出缓冲的帧
    int ret = avcodec_send_frame(m_codecCtx, nullptr);
    if (ret < 0) return false;

    AVPacket* pkt = av_packet_alloc();
    while (ret >= 0) {
        ret = avcodec_receive_packet(m_codecCtx, pkt);
        if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) break;
        if (ret < 0) { av_packet_free(&pkt); return false; }
        out.insert(out.end(), pkt->data, pkt->data + pkt->size);
        av_packet_unref(pkt);
    }
    av_packet_free(&pkt);
    return true;
}

void H264Encoder::close() {
    if (m_swsCtx) { sws_freeContext(m_swsCtx); m_swsCtx = nullptr; }
    if (m_frame) { av_frame_free(&m_frame); m_frame = nullptr; }
    if (m_codecCtx) { avcodec_free_context(&m_codecCtx); m_codecCtx = nullptr; }
    m_pts = 0;
    m_forceKeyFrame.store(false);
}
