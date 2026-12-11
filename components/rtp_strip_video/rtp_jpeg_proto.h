/**
 * @file rtp_jpeg_proto.h
 * @brief RFC 3550 RTP + RFC 2435 JPEG payload 解析（不持有缓冲）
 *
 * 约定（与 tools/mp4_rtp_send.py 对齐）：
 * - Payload Type = 26 (JPEG)
 * - 分片载荷为完整 JPEG 码流按 Fragment Offset 切开（含 SOI/EOI）
 * - Width/Height 以 8 像素为单位（240 → 30）
 *
 * 头结构体按线序布局。位域顺序按 GCC 小端（ESP32）：同一字节内从低位向高位分配，
 * 与 RTP 线上「高位先出现」的字节布局对齐。
 */

#ifndef RTP_JPEG_PROTO_H
#define RTP_JPEG_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include "esp_err.h"
#include "lwip/def.h"   /* ntohs / ntohl */

#ifdef __cplusplus
extern "C" {
#endif

#define RTP_JPEG_PT_DEFAULT     26
#define RTP_HDR_LEN             12
#define RTP_JPEG_HDR_MIN_LEN    8

/**
 * RFC 3550 固定头（12 字节）
 *   [V:2 P:1 X:1 CC:4] [M:1 PT:7] seq:16BE timestamp:32BE SSRC:32BE
 */
typedef struct __attribute__((packed)) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
    uint8_t cc : 4;
    uint8_t x  : 1;
    uint8_t p  : 1;
    uint8_t v  : 2;
    uint8_t pt : 7;
    uint8_t m  : 1;
#else
    uint8_t v  : 2;
    uint8_t p  : 1;
    uint8_t x  : 1;
    uint8_t cc : 4;
    uint8_t m  : 1;
    uint8_t pt : 7;
#endif
    uint16_t seq;       /* network order */
    uint32_t timestamp; /* network order */
    uint32_t ssrc;      /* network order */
} rtp_hdr_t;

_Static_assert(sizeof(rtp_hdr_t) == RTP_HDR_LEN, "rtp_hdr_t must be 12 bytes");

/**
 * RFC 2435 JPEG 头（8 字节）
 *   Type-specific:8 | Fragment Offset:24BE | Type:8 | Q:8 | Width:8 | Height:8
 */
typedef struct __attribute__((packed)) {
    uint8_t type_specific;
    uint8_t fragment_offset[3];
    uint8_t type;
    uint8_t q;
    uint8_t width;   /* 单位：8 像素 */
    uint8_t height;
} jpeg_payload_hdr_t;

_Static_assert(sizeof(jpeg_payload_hdr_t) == RTP_JPEG_HDR_MIN_LEN, "jpeg_payload_hdr_t must be 8 bytes");

typedef struct {
    rtp_hdr_t          rtp;
    jpeg_payload_hdr_t jpeg;
    const uint8_t     *payload;
    size_t             payload_len;
} rtp_jpeg_packet_t;

#define rtp_hdr_version(h)      ((uint8_t)((h)->v))
#define rtp_hdr_padding(h)      ((bool)((h)->p != 0))
#define rtp_hdr_extension(h)    ((bool)((h)->x != 0))
#define rtp_hdr_cc(h)           ((uint8_t)((h)->cc))
#define rtp_hdr_marker(h)       ((bool)((h)->m != 0))
#define rtp_hdr_pt(h)           ((uint8_t)((h)->pt))
#define rtp_hdr_seq(h)          ((uint16_t)ntohs((h)->seq))
#define rtp_hdr_timestamp(h)    ((uint32_t)ntohl((h)->timestamp))
#define rtp_hdr_ssrc(h)         ((uint32_t)ntohl((h)->ssrc))

#define jpeg_hdr_frag_offset(h) \
    ((((uint32_t)(h)->fragment_offset[0]) << 16) | \
     (((uint32_t)(h)->fragment_offset[1]) << 8)  | \
     ((uint32_t)(h)->fragment_offset[2]))

esp_err_t rtp_jpeg_parse(const uint8_t *udp_payload, size_t len, rtp_jpeg_packet_t *out);

#ifdef __cplusplus
}
#endif

#endif /* RTP_JPEG_PROTO_H */
