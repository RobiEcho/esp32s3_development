#include "rtp_jpeg_proto.h"

esp_err_t rtp_jpeg_parse(const uint8_t *udp_payload, size_t len, rtp_jpeg_packet_t *out)
{
    if (!udp_payload || !out || len < RTP_HDR_LEN + RTP_JPEG_HDR_MIN_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, sizeof(*out));
    memcpy(&out->rtp, udp_payload, RTP_HDR_LEN);

    if (rtp_hdr_version(&out->rtp) != 2) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t off = RTP_HDR_LEN + (size_t)rtp_hdr_cc(&out->rtp) * 4u;
    if (off > len) {
        return ESP_ERR_INVALID_SIZE;
    }

    if (rtp_hdr_extension(&out->rtp)) {
        if (off + 4 > len) {
            return ESP_ERR_INVALID_SIZE;
        }
        uint16_t ext_len_words = ((uint16_t)udp_payload[off + 2] << 8) | udp_payload[off + 3];
        off += 4u + (size_t)ext_len_words * 4u;
        if (off > len) {
            return ESP_ERR_INVALID_SIZE;
        }
    }

    size_t end = len;
    if (rtp_hdr_padding(&out->rtp)) {
        uint8_t pad_count = udp_payload[len - 1];
        if (pad_count == 0 || pad_count > len - off) {
            return ESP_ERR_INVALID_SIZE;
        }
        end = len - pad_count;
    }

    if (end < off + RTP_JPEG_HDR_MIN_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(&out->jpeg, udp_payload + off, RTP_JPEG_HDR_MIN_LEN);
    off += RTP_JPEG_HDR_MIN_LEN;

    uint32_t frag_offset = jpeg_hdr_frag_offset(&out->jpeg);

    /* Q >= 128：第一包后跟量化表扩展 */
    if (out->jpeg.q >= 128 && frag_offset == 0) {
        if (off + 4 > end) {
            return ESP_ERR_INVALID_SIZE;
        }
        uint16_t qlen = ((uint16_t)udp_payload[off + 2] << 8) | udp_payload[off + 3];
        off += 4u + (size_t)qlen;
        if (off > end) {
            return ESP_ERR_INVALID_SIZE;
        }
    }

    /* type 64..127：第一包后跟 restart 头 */
    if (out->jpeg.type >= 64 && out->jpeg.type <= 127 && frag_offset == 0) {
        if (off + 4 > end) {
            return ESP_ERR_INVALID_SIZE;
        }
        off += 4;
    }

    if (off > end) {
        return ESP_ERR_INVALID_SIZE;
    }

    out->payload = udp_payload + off;
    out->payload_len = end - off;
    return ESP_OK;
}
