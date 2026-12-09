#include "demo.h"

#if SELECTED_DEMO == DEMO_UDP_VIDEO_STRIP

#include "udp_strip_proto.h"
#include "wifi_manager.h"
#include "udp_server.h"
#include "st7789_lcd.h"
#include "ws2812_led.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_jpeg_common.h"
#include "esp_jpeg_dec.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "freertos/queue.h"
#include <stdbool.h>
#include <string.h>

static const char *TAG = "udp_strip";

#define FRAME_TIMEOUT_MS        150
#define JPEG_FRAME_POOL_SIZE    3
#define MAX_JPEG_FRAME_SIZE     (32 * 1024)
#define MAX_CHUNKS_PER_FRAME    64
#define LCD_W                   240
#define LCD_H                   240
#define STRIP_MAX_LINES         16
#define STRIP_BUF_SIZE          (LCD_W * STRIP_MAX_LINES * 2)
#define DECODE_QUEUE_LEN        3
#define STATS_INTERVAL_MS       5000

typedef enum {
    SLOT_FREE = 0,
    SLOT_ASSEMBLING,
    SLOT_QUEUED,   /* 已入解码队列，缓冲仍被 decode 占用，不可复用 */
} slot_state_t;

typedef struct {
    uint8_t *buffer;
    uint32_t frame_id;
    uint32_t total_size;
    uint32_t received_bytes;
    uint16_t n_chunks;
    uint32_t chunk_offsets[MAX_CHUNKS_PER_FRAME];
    int64_t  start_time_ms;
    slot_state_t state;
} jpeg_slot_t;

typedef struct {
    jpeg_slot_t slots[JPEG_FRAME_POOL_SIZE];
    uint8_t next_alloc;
    SemaphoreHandle_t mutex;
} jpeg_pool_t;

typedef struct {
    uint8_t *data;
    uint32_t size;
    uint8_t  pool_idx;
} jpeg_frame_msg_t;

typedef struct {
    uint32_t assembled;
    uint32_t dropped;
    uint32_t decoded;
    uint32_t decode_fail;
    uint32_t strips;
    uint32_t last_process_count;
    uint32_t last_strip_h;
} strip_stats_t;

static jpeg_pool_t s_pool;
static QueueHandle_t s_decode_q;
static jpeg_dec_handle_t s_jpeg_dec;
static uint8_t *s_strip_buf[2];
static SemaphoreHandle_t s_strip_free[2];
static SemaphoreHandle_t s_dma_idle;       /* SPI 单通道：上一笔 color DMA 完成 */
static volatile uint8_t s_dma_strip_idx;
static strip_stats_t s_stats;
static portMUX_TYPE s_stats_lock = portMUX_INITIALIZER_UNLOCKED;

static esp_err_t jpeg_pool_init(void)
{
    memset(&s_pool, 0, sizeof(s_pool));
    for (int i = 0; i < JPEG_FRAME_POOL_SIZE; i++) {
        s_pool.slots[i].buffer = heap_caps_malloc(MAX_JPEG_FRAME_SIZE, MALLOC_CAP_SPIRAM);
        if (!s_pool.slots[i].buffer) {
            ESP_LOGE(TAG, "JPEG pool alloc failed @%d", i);
            for (int j = 0; j < i; j++) {
                heap_caps_free(s_pool.slots[j].buffer);
                s_pool.slots[j].buffer = NULL;
            }
            return ESP_ERR_NO_MEM;
        }
    }
    s_pool.mutex = xSemaphoreCreateMutex();
    if (!s_pool.mutex) {
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "JPEG pool: %d x %dKB PSRAM", JPEG_FRAME_POOL_SIZE, MAX_JPEG_FRAME_SIZE / 1024);
    return ESP_OK;
}

static int8_t find_slot(uint32_t frame_id)
{
    for (int i = 0; i < JPEG_FRAME_POOL_SIZE; i++) {
        if (s_pool.slots[i].state == SLOT_ASSEMBLING &&
            s_pool.slots[i].frame_id == frame_id) {
            return (int8_t)i;
        }
    }
    return -1;
}

static int8_t alloc_slot(void)
{
    uint8_t start = s_pool.next_alloc;
    uint8_t i = start;
    do {
        if (s_pool.slots[i].state == SLOT_FREE) {
            s_pool.next_alloc = (i + 1) % JPEG_FRAME_POOL_SIZE;
            return (int8_t)i;
        }
        i = (i + 1) % JPEG_FRAME_POOL_SIZE;
    } while (i != start);
    return -1;
}

static void release_slot(uint8_t idx)
{
    if (idx < JPEG_FRAME_POOL_SIZE) {
        s_pool.slots[idx].state = SLOT_FREE;
    }
}

static void init_slot(uint8_t idx, uint32_t frame_id, uint32_t total_size)
{
    jpeg_slot_t *s = &s_pool.slots[idx];
    s->frame_id = frame_id;
    s->total_size = total_size;
    s->received_bytes = 0;
    s->n_chunks = 0;
    s->start_time_ms = esp_timer_get_time() / 1000;
    s->state = SLOT_ASSEMBLING;
}

static bool chunk_already_seen(const jpeg_slot_t *s, uint32_t offset)
{
    for (uint16_t i = 0; i < s->n_chunks; i++) {
        if (s->chunk_offsets[i] == offset) {
            return true;
        }
    }
    return false;
}

static void cleanup_timeout_slots(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    for (int i = 0; i < JPEG_FRAME_POOL_SIZE; i++) {
        if (s_pool.slots[i].state == SLOT_ASSEMBLING &&
            (now - s_pool.slots[i].start_time_ms) > FRAME_TIMEOUT_MS) {
            ESP_LOGW(TAG, "frame#%lu timeout, drop slot %d",
                     (unsigned long)s_pool.slots[i].frame_id, i);
            release_slot(i);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
        }
    }
}

static void udp_recv_handler(const uint8_t *data, size_t len,
                             const char *src_addr, uint16_t src_port)
{
    (void)src_addr;
    (void)src_port;

    if (len < sizeof(udp_strip_hdr_t)) {
        return;
    }

    udp_strip_hdr_t hdr;
    memcpy(&hdr, data, sizeof(hdr));

    if (hdr.magic != UDP_STRIP_MAGIC ||
        hdr.version != UDP_STRIP_VERSION ||
        hdr.header_len != UDP_STRIP_HEADER_LEN) {
        return;
    }

    if (hdr.chunk_len == 0 ||
        (size_t)hdr.chunk_len != (len - sizeof(udp_strip_hdr_t)) ||
        hdr.total_size == 0 ||
        hdr.total_size > MAX_JPEG_FRAME_SIZE ||
        (uint32_t)hdr.offset + hdr.chunk_len > hdr.total_size) {
        return;
    }

    xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
    cleanup_timeout_slots();

    int8_t idx = find_slot(hdr.frame_id);
    if (idx < 0) {
        idx = alloc_slot();
        if (idx < 0) {
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
            xSemaphoreGive(s_pool.mutex);
            return;
        }
        init_slot(idx, hdr.frame_id, hdr.total_size);
    }

    jpeg_slot_t *slot = &s_pool.slots[idx];
    if (slot->total_size != hdr.total_size) {
        release_slot(idx);
        portENTER_CRITICAL(&s_stats_lock);
        s_stats.dropped++;
        portEXIT_CRITICAL(&s_stats_lock);
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    if (chunk_already_seen(slot, hdr.offset)) {
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    if (slot->n_chunks >= MAX_CHUNKS_PER_FRAME) {
        release_slot(idx);
        portENTER_CRITICAL(&s_stats_lock);
        s_stats.dropped++;
        portEXIT_CRITICAL(&s_stats_lock);
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    memcpy(slot->buffer + hdr.offset, data + sizeof(udp_strip_hdr_t), hdr.chunk_len);
    slot->chunk_offsets[slot->n_chunks++] = hdr.offset;
    slot->received_bytes += hdr.chunk_len;

    if (slot->received_bytes == slot->total_size) {
        jpeg_frame_msg_t msg = {
            .data = slot->buffer,
            .size = slot->total_size,
            .pool_idx = (uint8_t)idx,
        };
        /* QUEUED：解码完成前不可被 alloc 复用 */
        slot->state = SLOT_QUEUED;

        portENTER_CRITICAL(&s_stats_lock);
        s_stats.assembled++;
        portEXIT_CRITICAL(&s_stats_lock);

        if (xQueueSend(s_decode_q, &msg, 0) != pdTRUE) {
            release_slot(idx);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
        }
    }

    xSemaphoreGive(s_pool.mutex);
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
    ESP_LOGI(TAG, "dual strip DMA buf: 2 x %d B internal", STRIP_BUF_SIZE);
    return ESP_OK;
}

static void decode_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "decode+DMA task on core %d", xPortGetCoreID());

    jpeg_frame_msg_t msg;
    uint8_t strip_i = 0;

    while (1) {
        if (xQueueReceive(s_decode_q, &msg, portMAX_DELAY) != pdTRUE) {
            continue;
        }

        jpeg_dec_io_t jpeg_io = {
            .inbuf = msg.data,
            .inbuf_len = (int)msg.size,
            .outbuf = NULL,
        };
        jpeg_dec_header_info_t info = {0};

        jpeg_error_t ret = jpeg_dec_parse_header(s_jpeg_dec, &jpeg_io, &info);
        if (ret != JPEG_ERR_OK) {
            ESP_LOGE(TAG, "parse_header fail %d", (int)ret);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.decode_fail++;
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        if (info.width != LCD_W || info.height != LCD_H) {
            ESP_LOGW(TAG, "size %ux%u (expect %dx%d), drop",
                     info.width, info.height, LCD_W, LCD_H);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.decode_fail++;
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        int outbuf_len = 0;
        ret = jpeg_dec_get_outbuf_len(s_jpeg_dec, &outbuf_len);
        if (ret != JPEG_ERR_OK || outbuf_len <= 0 || outbuf_len > STRIP_BUF_SIZE) {
            ESP_LOGE(TAG, "outbuf_len invalid: %d", outbuf_len);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.decode_fail++;
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        int process_count = 0;
        ret = jpeg_dec_get_process_count(s_jpeg_dec, &process_count);
        if (ret != JPEG_ERR_OK || process_count <= 0) {
            ESP_LOGE(TAG, "process_count invalid: %d", process_count);
            portENTER_CRITICAL(&s_stats_lock);
            s_stats.decode_fail++;
            s_stats.dropped++;
            portEXIT_CRITICAL(&s_stats_lock);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        int y = 0;
        bool frame_ok = true;
        uint32_t strip_h_sample = 0;

        for (int b = 0; b < process_count; b++) {
            /* 等本条带空闲 → 解码（可与另一条带的 SPI DMA 重叠） */
            if (xSemaphoreTake(s_strip_free[strip_i], pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "strip%d free timeout", strip_i);
                frame_ok = false;
                break;
            }

            jpeg_io.outbuf = s_strip_buf[strip_i];
            ret = jpeg_dec_process(s_jpeg_dec, &jpeg_io);
            if (ret != JPEG_ERR_OK) {
                ESP_LOGE(TAG, "process strip %d fail %d", b, (int)ret);
                xSemaphoreGive(s_strip_free[strip_i]);
                frame_ok = false;
                break;
            }

            int strip_h = jpeg_io.out_size / (LCD_W * 2);
            if (strip_h <= 0 || y + strip_h > LCD_H) {
                ESP_LOGE(TAG, "bad strip_h=%d y=%d", strip_h, y);
                xSemaphoreGive(s_strip_free[strip_i]);
                frame_ok = false;
                break;
            }
            if (b == 0) {
                strip_h_sample = (uint32_t)strip_h;
            }

            /* SPI 单通道：等上一笔 DMA 完成后再 kick，避免 strip 索引竞态 */
            if (xSemaphoreTake(s_dma_idle, pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "DMA idle timeout");
                xSemaphoreGive(s_strip_free[strip_i]);
                frame_ok = false;
                break;
            }
            s_dma_strip_idx = strip_i;
            st7789_lcd_draw_bitmap(0, y, LCD_W, y + strip_h, s_strip_buf[strip_i]);

            portENTER_CRITICAL(&s_stats_lock);
            s_stats.strips++;
            portEXIT_CRITICAL(&s_stats_lock);

            y += strip_h;
            strip_i ^= 1;
        }

        xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
        release_slot(msg.pool_idx);
        xSemaphoreGive(s_pool.mutex);

        portENTER_CRITICAL(&s_stats_lock);
        if (frame_ok) {
            s_stats.decoded++;
            s_stats.last_process_count = (uint32_t)process_count;
            s_stats.last_strip_h = strip_h_sample;
        } else {
            s_stats.decode_fail++;
            s_stats.dropped++;
        }
        portEXIT_CRITICAL(&s_stats_lock);
    }
}

static void stats_task(void *arg)
{
    (void)arg;
    uint32_t prev_decoded = 0;
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(STATS_INTERVAL_MS));

        strip_stats_t snap;
        portENTER_CRITICAL(&s_stats_lock);
        snap = s_stats;
        portEXIT_CRITICAL(&s_stats_lock);

        uint32_t delta = snap.decoded - prev_decoded;
        prev_decoded = snap.decoded;
        float fps = (float)delta * 1000.0f / (float)STATS_INTERVAL_MS;

        ESP_LOGI(TAG,
                 "FPS=%.1f | assembled=%lu decoded=%lu dropped=%lu fail=%lu "
                 "strips=%lu | strip_h=%lu process_count=%lu",
                 fps,
                 (unsigned long)snap.assembled,
                 (unsigned long)snap.decoded,
                 (unsigned long)snap.dropped,
                 (unsigned long)snap.decode_fail,
                 (unsigned long)snap.strips,
                 (unsigned long)snap.last_strip_h,
                 (unsigned long)snap.last_process_count);
    }
}

void demo_udp_video_strip(void)
{
    ws2812_led_init();
    ws2812_led_set_color(30, 0, 0);

    if (st7789_lcd_init() != ESP_OK) {
        ESP_LOGE(TAG, "LCD init failed");
        return;
    }
    if (jpeg_pool_init() != ESP_OK || strip_bufs_init() != ESP_OK) {
        ESP_LOGE(TAG, "buffer init failed");
        return;
    }

    s_decode_q = xQueueCreate(DECODE_QUEUE_LEN, sizeof(jpeg_frame_msg_t));
    if (!s_decode_q) {
        ESP_LOGE(TAG, "decode queue create failed");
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
    ESP_LOGI(TAG, "ESP_NEW_JPEG block_enable strip decoder ready");

    if (st7789_lcd_register_trans_done_cb(st7789_trans_done_cb, NULL) != ESP_OK) {
        ESP_LOGE(TAG, "trans_done cb register failed");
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

    if (udp_server_start(UDP_STRIP_PORT, udp_recv_handler) != ESP_OK) {
        ESP_LOGE(TAG, "udp_server_start failed");
        return;
    }
    ws2812_led_set_color(0, 30, 0);

    /* CPU1: decode + kick DMA; CPU0: WiFi/UDP assemble (udp_server already on 0) */
    xTaskCreatePinnedToCore(decode_task, "strip_dec", 8192, NULL, 5, NULL, 1);
    xTaskCreatePinnedToCore(stats_task, "strip_stats", 3072, NULL, 3, NULL, 0);

    ESP_LOGI(TAG, "STSP UDP strip video ready — %s:%d", ip_str, UDP_STRIP_PORT);
    ESP_LOGI(TAG, "Sender: magic=0x%08X LE header 24B, see udp_strip_proto.h / tools/udp_strip_send.py",
             UDP_STRIP_MAGIC);
}

#endif /* SELECTED_DEMO == DEMO_UDP_VIDEO_STRIP */
