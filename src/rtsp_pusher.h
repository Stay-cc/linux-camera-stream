#ifndef RTSP_PUSHER_H
#define RTSP_PUSHER_H

#include <cstdint>
#include <string>

// 前置声明（避免头文件引入 FFmpeg 头）
struct AVFormatContext;
struct AVStream;
struct AVCodecContext;

// RTSP 推流器封装（第 4 周）
//
// 职责：用 FFmpeg libavformat 把 H.264 裸流封装成 RTSP 流并推出去。
//
// 面试重点：
//   - RTSP 与 RTP 的关系：RTSP 负责"控制"（建立/播放/暂停），RTP 负责"传输"媒体数据
//   - 推流流程：avformat_alloc_output_context -> avio_open -> 写封装头
//               -> 逐包 av_interleaved_write_frame -> 写尾
class RtspPusher {
public:
    RtspPusher();
    ~RtspPusher();

    // 初始化推流
    // url: RTSP 推流地址，如 "rtsp://127.0.0.1:8554/live"
    // width/height/fps: 视频参数（用于封装头）
    // 需要传入编码器上下文（含 extradata，即 SPS/PPS）
    bool init(const std::string& url, int width, int height, int fps,
              AVCodecContext* codecCtx);

    // 写入一段 H.264 数据（一个编码包）
    bool writePacket(const uint8_t* data, int size);

    // 结束推流，写封装尾
    void close();

    bool isOpen() const { return m_opened; }

private:
    AVFormatContext* m_fmtCtx = nullptr;
    AVStream* m_stream = nullptr;
    bool m_opened = false;
};

#endif // RTSP_PUSHER_H
