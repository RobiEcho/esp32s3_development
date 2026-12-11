/**
 * @file rtp_strip_video.h
 * @brief RTP/JPEG 收流 + block 条带解码上屏；入口 rtp_strip_video_run()
 */

#ifndef RTP_STRIP_VIDEO_H
#define RTP_STRIP_VIDEO_H

#ifdef __cplusplus
extern "C" {
#endif

/** 阻塞式启动：WiFi → UDP:5004 → 组帧 → strip 解码上屏 */
void rtp_strip_video_run(void);

#ifdef __cplusplus
}
#endif

#endif /* RTP_STRIP_VIDEO_H */
