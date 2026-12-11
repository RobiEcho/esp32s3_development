/**
 * @file rtp_strip_video.c
 * @brief 业务：UDP 收 RTP/JPEG → 帧池 → ESP_NEW_JPEG block 双条带 DMA 上屏
 */

#include "rtp_strip_video.h"
#include "rtp_jpeg_proto.h"
#include "jpeg_frame_pool.h"
#include "wifi_manager.h"
#include "udp_server.h"
#include "st7789_lcd.h"
#include "ws2812_led.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <string.h>

static const char *TAG = "rtp_strip";

#define RTP_UDP_PORT            5004
#define LCD_W                   240
#define LCD_H                   240
#define STRIP_MAX_LINES         16
#define STRIP_BUF_SIZE          (LCD_W * STRIP_MAX_LINES * 2)
#define DECODE_QUEUE_LEN        3

static jpeg_frame_pool_t *s_pool;
static QueueHandle_t s_decode_q;
static jpeg_dec_handle_t s_jpeg_dec;

static uint8_t *s_strip_buf[2];
static SemaphoreHandle_t s_strip_free[2];
static SemaphoreHandle_t s_dma_idle;
static volatile uint8_t s_dma_strip_idx;

static void udp_recv_handler(const uint8_t *data, size_t len,
                             const char *src_addr, uint16_t src_port)
{
    (void)src_addr;
    (void)src_port;

    rtp_jpeg_packet_t pkt;
    if (rtp_jpeg_parse(data, len, &pkt) != ESP_OK) {
        return;
    }
    if (rtp_hdr_pt(&pkt.rtp) != RTP_JPEG_PT_DEFAULT || pkt.payload_len == 0) {
        return;
    }

    jpeg_frame_done_t done;
    if (jpeg_frame_pool_write_rtp(s_pool, &pkt, &done)) {
        if (xQueueSend(s_decode_q, &done, 0) != pdTRUE) {
            jpeg_frame_pool_release(s_pool, done.slot_idx);
        }
    }
}

static bool IRAM_ATTR st7789_trans_done_cb(esp_lcd_panel_io_handle_t panel_io,
                                           esp_lcd_panel_io_event_data_t *edata,
                                           void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t hp = pdFALSE;
    uint8_t idx = s_dma_strip_idx;
    if (idx < 2 && s_strip_free[idx]) {
        xSemaphoreGiveFromISR(s_strip_free[idx], &hp);
    }
    if (s_dma_idle) {
        BaseType_t hp2 = pdFALSE;
        xSemaphoreGiveFromISR(s_dma_idle, &hp2);
        hp = (hp == pdTRUE || hp2 == pdTRUE) ? pdTRUE : pdFALSE;
    }
    return hp == pdTRUE;
}

static esp_err_t strip_bufs_init(void)
{
    for (int i = 0; i < 2; i++) {
        s_strip_buf[i] = heap_caps_aligned_alloc(
            16, STRIP_BUF_SIZE, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
        if (!s_strip_buf[i]) {
            ESP_LOGE(TAG, "strip buf %d alloc failed", i);
            return ESP_ERR_NO_MEM;
        }
        s_strip_free[i] = xSemaphoreCreateBinary();
        if (!s_strip_free[i]) {
            return ESP_ERR_NO_MEM;
        }
        xSemaphoreGive(s_strip_free[i]);
    }
    s_dma_idle = xSemaphoreCreateBinary();
    if (!s_dma_idle) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_dma_idle);
    return ESP_OK;
}

static void decode_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "decode+DMA on core %d", xPortGetCoreID());

    jpeg_frame_done_t frame;
    uint8_t strip_i = 0;

    while (1) {
        if (xQueueReceive(s_decode_q, &frame, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        jpeg_dec_io_t jpeg_io = {
            .inbuf = frame.data,
            .inbuf_len = (int)frame.size,
            .outbuf = NULL,
        };
        jpeg_dec_header_info_t info = {0};

        jpeg_error_t ret = jpeg_dec_parse_header(s_jpeg_dec, &jpeg_io, &info);
        if (ret != JPEG_ERR_OK) {
            ESP_LOGE(TAG, "parse_header fail %d", (int)ret);
            jpeg_frame_pool_release(s_pool, frame.slot_idx);
            continue;
        }

        if (info.width != LCD_W || info.height != LCD_H) {
            ESP_LOGW(TAG, "size %ux%u drop", info.width, info.height);
            jpeg_frame_pool_release(s_pool, frame.slot_idx);
            continue;
        }

        int outbuf_len = 0;
        ret = jpeg_dec_get_outbuf_len(s_jpeg_dec, &outbuf_len);
        if (ret != JPEG_ERR_OK || outbuf_len <= 0 || outbuf_len > STRIP_BUF_SIZE) {
            ESP_LOGE(TAG, "outbuf_len %d", outbuf_len);
            jpeg_frame_pool_release(s_pool, frame.slot_idx);
            continue;
        }

        int process_count = 0;
        ret = jpeg_dec_get_process_count(s_jpeg_dec, &process_count);
        if (ret != JPEG_ERR_OK || process_count <= 0) {
            ESP_LOGE(TAG, "process_count %d", process_count);
            jpeg_frame_pool_release(s_pool, frame.slot_idx);
            continue;
        }

        int y = 0;
        for (int b = 0; b < process_count; b++) {
            if (xSemaphoreTake(s_strip_free[strip_i], pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "strip%d free timeout", strip_i);
                break;
            }

            jpeg_io.outbuf = s_strip_buf[strip_i];
            ret = jpeg_dec_process(s_jpeg_dec, &jpeg_io);
            if (ret != JPEG_ERR_OK) {
                ESP_LOGE(TAG, "process %d fail %d", b, (int)ret);
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }

            int strip_h = jpeg_io.out_size / (LCD_W * 2);
            if (strip_h <= 0 || y + strip_h > LCD_H) {
                ESP_LOGE(TAG, "bad strip_h=%d y=%d", strip_h, y);
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }

            if (xSemaphoreTake(s_dma_idle, pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "DMA idle timeout");
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }
            s_dma_strip_idx = strip_i;
            st7789_lcd_draw_bitmap(0, y, LCD_W, y + strip_h, s_strip_buf[strip_i]);

            y += strip_h;
            strip_i ^= 1;
        }

        jpeg_frame_pool_release(s_pool, frame.slot_idx);
    }
}

void rtp_strip_video_run(void)
{
    ws2812_led_init();
    ws2812_led_set_color(30, 0, 0);

    if (st7789_lcd_init() != ESP_OK) {
        ESP_LOGE(TAG, "LCD init failed");
        return;
    }

    if (jpeg_frame_pool_create(&s_pool) != ESP_OK) {
        ESP_LOGE(TAG, "pool create failed");
        return;
    }
    if (strip_bufs_init() != ESP_OK) {
        ESP_LOGE(TAG, "strip buf init failed");
        return;
    }

    s_decode_q = xQueueCreate(DECODE_QUEUE_LEN, sizeof(jpeg_frame_done_t));
    if (!s_decode_q) {
        ESP_LOGE(TAG, "decode queue failed");
        return;
    }

    jpeg_dec_config_t config = {
        .output_type = JPEG_PIXEL_FORMAT_RGB565_BE,
        .scale = {.width = 0, .height = 0},
        .clipper = {.width = 0, .height = 0},
        .rotate = JPEG_ROTATE_0D,
        .block_enable = true,
    };
    if (jpeg_dec_open(&config, &s_jpeg_dec) != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "jpeg_dec_open failed");
        return;
    }

    if (st7789_lcd_register_trans_done_cb(st7789_trans_done_cb, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "trans_done cb failed");
        return;
    }

    if (wifi_start() != ESP_OK) {
        ESP_LOGE(TAG, "wifi_start failed");
        return;
    }
    while (wifi_get_state() != WIFI_STATE_CONNECTED) {
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    ws2812_led_set_color(30, 30, 0);

    char ip_str[16] = {0};
    wifi_get_ipv4(ip_str, sizeof(ip_str));

    if (udp_server_start(RTP_UDP_PORT, udp_recv_handler) != ESP_OK) {
        ESP_LOGE(TAG, "udp_server_start failed");
        return;
    }
    ws2812_led_set_color(0, 30, 0);

    xTaskCreatePinnedToCore(decode_task, "rtp_dec", 8192, NULL, 5, NULL, 1);

    ESP_LOGI(TAG, "RTP/JPEG strip ready — %s:%d (PT=%d)", ip_str, RTP_UDP_PORT, RTP_JPEG_PT_DEFAULT);
    ESP_LOGI(TAG, "Send with: python tools/mp4_rtp_send.py --input a.mp4 --host %s --port %d",
             ip_str, RTP_UDP_PORT);
}
