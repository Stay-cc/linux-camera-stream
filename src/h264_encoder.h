#ifndef H264_ENCODER_H
#define H264_ENCODER_H

#include <atomic>
#include <cstdint>
#include <vector>
#include <string>

// 前置声明（避免在头文件引入 FFmpeg 头，保持接口干净）
struct AVCodecContext;
struct AVFrame;
struct SwsContext;

// H.264 编码器封装（第 3 周）
//
// 职责：
//   1. 把 V4L2 采集到的 YUYV（YUV422）原始帧，通过 sws_scale 转成 YUV420P
//      （libx264 编码器要求的输入格式）；
//   2. 用 libavcodec 编码成 H.264 裸流（Annex-B 格式）。
//
// 面试重点：
//   - YUYV(4:2:2) 与 YUV420P(4:2:0) 的区别，为什么编码要用 420
//   - H.264 编码流程：avcodec_send_frame / avcodec_receive_packet
//   - I帧/P帧/B帧 的作用（GOP 结构）
class H264Encoder {
public:
    H264Encoder();
    ~H264Encoder();

    // 初始化编码器
    // width/height: 图像分辨率；fps: 帧率；bitrate: 目标码率(bps)
    bool init(int width, int height, int fps, int bitrate);

    // 编码一帧 YUYV 数据，输出 H.264 数据追加到 out
    // 返回 true 表示成功（可能产出 0 或多段 H.264 数据）
    bool encode(const uint8_t* yuyv, int yuyvSize, std::vector<uint8_t>& out);

    // 请求下一帧强制编码为 I 帧（设备重连恢复后调用，方便客户端立刻重新解码）
    void requestKeyFrame() { m_forceKeyFrame.store(true); }

    // 冲刷编码器剩余的缓冲数据（结束时调用）
    bool flush(std::vector<uint8_t>& out);

    // 释放所有资源
    void close();

    bool isOpen() const { return m_codecCtx != nullptr; }

    // 获取编码器上下文（供 RTSP 推流器读取 SPS/PPS 等参数）
    AVCodecContext* codecContext() const { return m_codecCtx; }

private:
    AVCodecContext* m_codecCtx = nullptr;
    AVFrame* m_frame = nullptr;
    SwsContext* m_swsCtx = nullptr;

    int m_width = 0;
    int m_height = 0;
    int64_t m_pts = 0;   // 递增的时间戳，编码器需要
    std::atomic<bool> m_forceKeyFrame{false}; // 下一帧是否强制 I 帧
};

#endif // H264_ENCODER_H
