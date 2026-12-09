/**
 * @file udp_strip_proto.h
 * @brief STSP (Strip Stream Protocol) — UDP JPEG 分包协议（小端）
 *
 * 端口：8889（与旧 UDP demo 8888 隔离）
 *
 * 包格式（全部小端）：
 *   magic      u32  = 0x50535453  // 内存序 'S','T','S','P'
 *   version    u8   = 1
 *   flags      u8   = 0
 *   header_len u16  = 24
 *   frame_id   u32  // 单调递增帧号
 *   total_size u32  // 本帧 JPEG 总字节数
 *   offset     u32  // 本分片在 JPEG 中的起始偏移
 *   chunk_len  u16  // 本分片 payload 长度
 *   reserved   u16  // 填 0
 *   payload[chunk_len]
 *
 * 发送端要点：
 * - 同一 frame_id 按 offset 覆盖 [0, total_size)，可乱序
 * - 建议 MTU 内分片（例如 payload <= 1400）
 * - 收端超时约 150ms 丢弃未收齐帧
 * - JPEG 建议 240x240，YUV420（条带高 16）
 *
 * Python 打包示例（见 tools/udp_strip_send.py）：
 *   struct.pack('<IBBHI I I H H', magic, 1, 0, 24, frame_id,
 *               total_size, offset, chunk_len, 0) + payload
 */

#ifndef UDP_STRIP_PROTO_H
#define UDP_STRIP_PROTO_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define UDP_STRIP_PORT           8889
#define UDP_STRIP_MAGIC          0x50535453u  /* 'STSP' LE */
#define UDP_STRIP_VERSION        1
#define UDP_STRIP_HEADER_LEN     24

typedef struct __attribute__((packed)) {
    uint32_t magic;
    uint8_t  version;
    uint8_t  flags;
    uint16_t header_len;
    uint32_t frame_id;
    uint32_t total_size;
    uint32_t offset;
    uint16_t chunk_len;
    uint16_t reserved;
} udp_strip_hdr_t;

_Static_assert(sizeof(udp_strip_hdr_t) == UDP_STRIP_HEADER_LEN, "STSP header must be 24 bytes");

#ifdef __cplusplus
}
#endif

#endif /* UDP_STRIP_PROTO_H */
