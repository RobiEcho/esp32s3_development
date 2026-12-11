/**
 * @file demo_udp_video_strip.c
 * @brief UDP + ESP_NEW_JPEG block 条带解码 + 双条带 DMA 上屏
 *
 * 数据流（与旧 demo_udp_video 的区别：不上整屏 RGB，边解边送）：
 *
 *   PC 发送 STSP 分包 (UDP:8889)
 *        │
 *        ▼
 *   udp_recv_handler  ──►  PSRAM 组帧池拼完整 JPEG
 *        │                    （收齐才入队，非边收边解）
 *        ▼
 *   s_decode_q
 *        │
 *        ▼
 *   decode_task (CPU1)
 *        │  block_enable=true
 *        │  每次 jpeg_dec_process → 约 240×16 RGB565 条带
 *        │  写入 s_strip_buf[0/1]（内部 DMA RAM 乒乓）
 *        │  立刻 draw_bitmap 该条带 → SPI DMA
 *        ▼
 *   ST7789
 *
 * 核分工：
 *   CPU0 — WiFi / udp_server 收包组帧
 *   CPU1 — 解码 + kick DMA（同任务，无独立 display 任务）
 */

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

/* ---------- 可调参数 ---------- */
#define FRAME_TIMEOUT_MS        150          /* 组帧超时：超时丢弃未收齐帧 */
#define JPEG_FRAME_POOL_SIZE    3            /* PSRAM 中同时拼装/排队的 JPEG 槽位数 */
#define MAX_JPEG_FRAME_SIZE     (32 * 1024)  /* 单帧 JPEG 上限 */
#define MAX_CHUNKS_PER_FRAME    64           /* 单帧最多分片数（用于去重） */
#define LCD_W                   240
#define LCD_H                   240
#define STRIP_MAX_LINES         16           /* YUV420 MCU 通常 16 行；条带缓冲按此预留 */
#define STRIP_BUF_SIZE          (LCD_W * STRIP_MAX_LINES * 2)  /* RGB565 */
#define DECODE_QUEUE_LEN        3

/* ---------- JPEG 组帧池槽位状态 ---------- */
typedef enum {
    SLOT_FREE = 0,       /* 空闲，可分配给新 frame_id */
    SLOT_ASSEMBLING,     /* 正在收 UDP 分片 */
    SLOT_QUEUED,         /* 已入解码队列；缓冲仍被 decode 使用，禁止复用 */
} slot_state_t;

/* 一个 JPEG 拼装槽：buffer 在 PSRAM，只存压缩码流，不是 RGB */
typedef struct {
    uint8_t *buffer;                             /* PSRAM：完整 JPEG 字节 */
    uint32_t frame_id;
    uint32_t total_size;                         /* 协议里的本帧总长 */
    uint32_t received_bytes;                     /* 已写入的唯一分片字节累计 */
    uint16_t n_chunks;
    uint32_t chunk_offsets[MAX_CHUNKS_PER_FRAME]; /* 已收 offset，用于去重 */
    int64_t  start_time_ms;
    slot_state_t state;
} jpeg_slot_t;

typedef struct {
    jpeg_slot_t slots[JPEG_FRAME_POOL_SIZE];
    uint8_t next_alloc;                          /* 轮转分配起点，减少饿死 */
    SemaphoreHandle_t mutex;
} jpeg_pool_t;

/* 解码队列消息：只传指针，不拷贝 JPEG */
typedef struct {
    uint8_t *data;
    uint32_t size;
    uint8_t  pool_idx;                           /* 解完后 release 对应槽 */
} jpeg_frame_msg_t;

/* ---------- 全局对象 ---------- */
static jpeg_pool_t s_pool;
static QueueHandle_t s_decode_q;
static jpeg_dec_handle_t s_jpeg_dec;

/*
 * 双条带乒乓（解码 ↔ 上屏中间缓冲）：
 *   s_strip_buf[0/1]  — 内部 DMA RAM，16 字节对齐，约 7.5KB × 2
 *   s_strip_free[i]   — 该条带可写（DMA 未占用）
 *   s_dma_idle        — SPI 上一笔 color 传完（单通道，串行 kick）
 *   s_dma_strip_idx   — 当前正在 DMA 的条带下标，供 trans_done 释放
 *
 * 时序示意：
 *   Take(free0) → process→buf0 → Take(dma_idle) → draw(0)
 *   Take(free1) → process→buf1（可与 buf0 的 DMA 重叠）→ Take(dma_idle) → draw(1)
 *   …
 */
static uint8_t *s_strip_buf[2];
static SemaphoreHandle_t s_strip_free[2];
static SemaphoreHandle_t s_dma_idle;
static volatile uint8_t s_dma_strip_idx;

/* =====================================================================
 *  JPEG 组帧池（PSRAM）
 * ===================================================================== */

static esp_err_t jpeg_pool_init(void)
{
    memset(&s_pool, 0, sizeof(s_pool));
    for (int i = 0; i < JPEG_FRAME_POOL_SIZE; i++) {
        /* 压缩帧放 PSRAM：体积大，且不直接给 SPI DMA */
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

/** 查找正在拼装的同一 frame_id */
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

/** 轮转分配空闲槽；QUEUED 槽不可抢 */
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

/** 按 offset 去重，避免重传把 received_bytes 加超 */
static bool chunk_already_seen(const jpeg_slot_t *s, uint32_t offset)
{
    for (uint16_t i = 0; i < s->n_chunks; i++) {
        if (s->chunk_offsets[i] == offset) {
            return true;
        }
    }
    return false;
}

/** 仅清理 ASSEMBLING 超时；QUEUED 由 decode 释放 */
static void cleanup_timeout_slots(void)
{
    int64_t now = esp_timer_get_time() / 1000;
    for (int i = 0; i < JPEG_FRAME_POOL_SIZE; i++) {
        if (s_pool.slots[i].state == SLOT_ASSEMBLING &&
            (now - s_pool.slots[i].start_time_ms) > FRAME_TIMEOUT_MS) {
            ESP_LOGW(TAG, "frame#%lu timeout, drop slot %d",
                     (unsigned long)s_pool.slots[i].frame_id, i);
            release_slot(i);
        }
    }
}

/* =====================================================================
 *  UDP 收包回调（跑在 udp_server 任务 / CPU0）
 *  协议见 udp_strip_proto.h：小端 STSP 头 + payload
 * ===================================================================== */

static void udp_recv_handler(const uint8_t *data, size_t len,
                             const char *src_addr, uint16_t src_port)
{
    (void)src_addr;
    (void)src_port;

    if (len < sizeof(udp_strip_hdr_t)) {
        return;
    }

    /* ESP32 小端，直接按内存布局解析 */
    udp_strip_hdr_t hdr;
    memcpy(&hdr, data, sizeof(hdr));

    if (hdr.magic != UDP_STRIP_MAGIC ||
        hdr.version != UDP_STRIP_VERSION ||
        hdr.header_len != UDP_STRIP_HEADER_LEN) {
        return;
    }

    /* chunk_len 必须与 UDP 剩余长度一致；offset+len 不得越出 total_size */
    if (hdr.chunk_len == 0 ||
        (size_t)hdr.chunk_len != (len - sizeof(udp_strip_hdr_t)) ||
        hdr.total_size == 0 ||
        hdr.total_size > MAX_JPEG_FRAME_SIZE ||
        (uint32_t)hdr.offset + hdr.chunk_len > hdr.total_size) {
        return;
    }

    xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
    cleanup_timeout_slots();

    /* 新 frame_id → 开槽；已有 → 继续拼 */
    int8_t idx = find_slot(hdr.frame_id);
    if (idx < 0) {
        idx = alloc_slot();
        if (idx < 0) {
            xSemaphoreGive(s_pool.mutex);
            return;
        }
        init_slot(idx, hdr.frame_id, hdr.total_size);
    }

    jpeg_slot_t *slot = &s_pool.slots[idx];
    /* 同 frame_id 但 total_size 矛盾 → 视为坏包，丢槽 */
    if (slot->total_size != hdr.total_size) {
        release_slot(idx);
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    if (chunk_already_seen(slot, hdr.offset)) {
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    if (slot->n_chunks >= MAX_CHUNKS_PER_FRAME) {
        release_slot(idx);
        xSemaphoreGive(s_pool.mutex);
        return;
    }

    /* 按 offset 写入 JPEG 缓冲（允许乱序到达） */
    memcpy(slot->buffer + hdr.offset, data + sizeof(udp_strip_hdr_t), hdr.chunk_len);
    slot->chunk_offsets[slot->n_chunks++] = hdr.offset;
    slot->received_bytes += hdr.chunk_len;

    /* 收齐：字节累计 == total_size（假设分片无重叠；去重已处理重传） */
    if (slot->received_bytes == slot->total_size) {
        jpeg_frame_msg_t msg = {
            .data = slot->buffer,
            .size = slot->total_size,
            .pool_idx = (uint8_t)idx,
        };
        slot->state = SLOT_QUEUED;   /* 解码完成前禁止 alloc */

        if (xQueueSend(s_decode_q, &msg, 0) != pdTRUE) {
            /* 队列满：立刻释放，避免槽位泄漏 */
            release_slot(idx);
        }
    }

    xSemaphoreGive(s_pool.mutex);
}

/* =====================================================================
 *  SPI color 传输完成回调（ISR）
 *  释放：当前条带可写 + SPI 可 kick 下一笔
 * ===================================================================== */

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
    return hp == pdTRUE;   /* true → 需要 yield */
}

/** 分配双条带内部 DMA 缓冲，并初始化“空闲”信号量 */
static esp_err_t strip_bufs_init(void)
{
    for (int i = 0; i < 2; i++) {
        /* jpeg 要求 16B 对齐；SPI DMA 要求内部 DMA 能力 RAM */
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
        xSemaphoreGive(s_strip_free[i]);   /* 初始：两条带都可写 */
    }
    s_dma_idle = xSemaphoreCreateBinary();
    if (!s_dma_idle) {
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_dma_idle);            /* 初始：SPI 空闲 */
    ESP_LOGI(TAG, "dual strip DMA buf: 2 x %d B internal", STRIP_BUF_SIZE);
    return ESP_OK;
}

/* =====================================================================
 *  解码 + 上屏任务（CPU1）
 *  输入：完整 JPEG；输出：多次 process → 条带 → draw_bitmap
 *  注意：不是“整帧 RGB 再切开”，而是库原生 block 条带输出
 * ===================================================================== */

static void decode_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "decode+DMA task on core %d", xPortGetCoreID());

    jpeg_frame_msg_t msg;
    uint8_t strip_i = 0;   /* 当前使用的乒乓下标，帧间连续翻转 */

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

        /* 1) 解析 JPEG 头，得到宽高；block 模式下后续才能 get_outbuf_len */
        jpeg_error_t ret = jpeg_dec_parse_header(s_jpeg_dec, &jpeg_io, &info);
        if (ret != JPEG_ERR_OK) {
            ESP_LOGE(TAG, "parse_header fail %d", (int)ret);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        if (info.width != LCD_W || info.height != LCD_H) {
            ESP_LOGW(TAG, "size %ux%u (expect %dx%d), drop",
                     info.width, info.height, LCD_W, LCD_H);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        /* 2) 单条带输出字节数（应 ≤ STRIP_BUF_SIZE） */
        int outbuf_len = 0;
        ret = jpeg_dec_get_outbuf_len(s_jpeg_dec, &outbuf_len);
        if (ret != JPEG_ERR_OK || outbuf_len <= 0 || outbuf_len > STRIP_BUF_SIZE) {
            ESP_LOGE(TAG, "outbuf_len invalid: %d", outbuf_len);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        /* 3) 本帧需调用 process 的次数（240/16=15 对 YUV420） */
        int process_count = 0;
        ret = jpeg_dec_get_process_count(s_jpeg_dec, &process_count);
        if (ret != JPEG_ERR_OK || process_count <= 0) {
            ESP_LOGE(TAG, "process_count invalid: %d", process_count);
            xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
            release_slot(msg.pool_idx);
            xSemaphoreGive(s_pool.mutex);
            continue;
        }

        /* 4) 条带循环：解一条 → 等 SPI 空闲 → 送屏 → 换另一条缓冲 */
        int y = 0;

        for (int b = 0; b < process_count; b++) {
            /* 等本条带 DMA 结束（首次立即成功；复用时等回调 Give） */
            if (xSemaphoreTake(s_strip_free[strip_i], pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "strip%d free timeout", strip_i);
                break;
            }

            /* 库直接把当前 MCU 条带写进 strip 缓冲 */
            jpeg_io.outbuf = s_strip_buf[strip_i];
            ret = jpeg_dec_process(s_jpeg_dec, &jpeg_io);
            if (ret != JPEG_ERR_OK) {
                ESP_LOGE(TAG, "process strip %d fail %d", b, (int)ret);
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }

            /* out_size 是本条带实际字节数 → 换算行数 */
            int strip_h = jpeg_io.out_size / (LCD_W * 2);
            if (strip_h <= 0 || y + strip_h > LCD_H) {
                ESP_LOGE(TAG, "bad strip_h=%d y=%d", strip_h, y);
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }

            /*
             * 等上一笔 SPI DMA 完成再 kick：
             * - 保证 s_dma_strip_idx 与回调一一对应
             * - 此时下一条带可能已解码完，实现「解与 DMA 重叠」
             */
            if (xSemaphoreTake(s_dma_idle, pdMS_TO_TICKS(200)) != pdTRUE) {
                ESP_LOGE(TAG, "DMA idle timeout");
                xSemaphoreGive(s_strip_free[strip_i]);
                break;
            }
            s_dma_strip_idx = strip_i;
            /* 异步：函数返回后 DMA 仍在传；完成走 trans_done */
            st7789_lcd_draw_bitmap(0, y, LCD_W, y + strip_h, s_strip_buf[strip_i]);

            y += strip_h;
            strip_i ^= 1;   /* 乒乓切换 */
        }

        /* JPEG 码流已用完，归还 PSRAM 槽（条带 DMA 可能仍在飞，由 strip_free 管） */
        xSemaphoreTake(s_pool.mutex, portMAX_DELAY);
        release_slot(msg.pool_idx);
        xSemaphoreGive(s_pool.mutex);
    }
}

/* =====================================================================
 *  Demo 入口
 * ===================================================================== */

void demo_udp_video_strip(void)
{
    ws2812_led_init();
    ws2812_led_set_color(30, 0, 0);   /* 红：启动中 */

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

    /* block_enable：每次 process 输出一整行 MCU 条带，不做应用层二次拼接 */
    jpeg_dec_config_t config = {
        .output_type = JPEG_PIXEL_FORMAT_RGB565_BE,  /* ST7789 大端 RGB565 */
        .scale = {.width = 0, .height = 0},
        .clipper = {.width = 0, .height = 0},
        .rotate = JPEG_ROTATE_0D,                    /* block 模式仅支持 0° */
        .block_enable = true,
    };
    if (jpeg_dec_open(&config, &s_jpeg_dec) != JPEG_ERR_OK) {
        ESP_LOGE(TAG, "jpeg_dec_open failed");
        return;
    }
    ESP_LOGI(TAG, "ESP_NEW_JPEG block_enable strip decoder ready");

    /* 须在开始 draw 前注册；init 里 clear_screen 发生在注册之前，不会误触发 */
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
    ws2812_led_set_color(30, 30, 0);   /* 黄：已联网 */

    char ip_str[16] = {0};
    wifi_get_ipv4(ip_str, sizeof(ip_str));

    if (udp_server_start(UDP_STRIP_PORT, udp_recv_handler) != ESP_OK) {
        ESP_LOGE(TAG, "udp_server_start failed");
        return;
    }
    ws2812_led_set_color(0, 30, 0);    /* 绿：就绪 */

    /* udp_server 已钉在 CPU0；解码钉在 CPU1 */
    xTaskCreatePinnedToCore(decode_task, "strip_dec", 8192, NULL, 5, NULL, 1);

    ESP_LOGI(TAG, "STSP UDP strip video ready — %s:%d", ip_str, UDP_STRIP_PORT);
    ESP_LOGI(TAG, "Sender: magic=0x%08X LE header 24B, see udp_strip_proto.h / tools/udp_strip_send.py",
             UDP_STRIP_MAGIC);
}

#endif /* SELECTED_DEMO == DEMO_UDP_VIDEO_STRIP */
