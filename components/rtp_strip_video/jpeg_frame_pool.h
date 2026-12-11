/**
 * @file jpeg_frame_pool.h
 * @brief PSRAM JPEG 组帧池（同组件内直接吃 rtp_jpeg_packet_t）
 *
 * 完成条件：
 * - marker 到达后 expected_size = 该包 offset + len（0 表示尚未见尾包）
 * - contiguous_end == expected_size（从 0 连续覆盖满）
 */

#ifndef JPEG_FRAME_POOL_H
#define JPEG_FRAME_POOL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "rtp_jpeg_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

/** 槽位数 / 单帧上限 / 拼装超时 —— 编译期固定，不可运行时改 */
#define JPEG_FRAME_POOL_SLOT_COUNT      3
#define JPEG_FRAME_POOL_MAX_FRAME_SIZE  (32 * 1024)
#define JPEG_FRAME_POOL_TIMEOUT_MS      150

typedef struct jpeg_frame_pool jpeg_frame_pool_t;

/** 完整一帧（也作解码队列元素） */
typedef struct {
    uint8_t *data;
    size_t   size;
    uint8_t  slot_idx;
} jpeg_frame_done_t;

esp_err_t jpeg_frame_pool_create(jpeg_frame_pool_t **out);
void jpeg_frame_pool_destroy(jpeg_frame_pool_t *pool);

/**
 * @brief 写入一包已解析的 RTP/JPEG；收齐则 *done 有效并返回 true
 * @note 成功完成后槽位为 QUEUED，调用方用完须 jpeg_frame_pool_release
 */
bool jpeg_frame_pool_write_rtp(jpeg_frame_pool_t *pool,
                               const rtp_jpeg_packet_t *pkt,
                               jpeg_frame_done_t *done);

void jpeg_frame_pool_release(jpeg_frame_pool_t *pool, uint8_t slot_idx);

void jpeg_frame_pool_cleanup_timeout(jpeg_frame_pool_t *pool);

#ifdef __cplusplus
}
#endif

#endif /* JPEG_FRAME_POOL_H */
