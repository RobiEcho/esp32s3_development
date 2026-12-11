#include "jpeg_frame_pool.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdlib.h>
#include <string.h>

static const char *TAG = "jpeg_pool";

#define MAX_RANGES 16

typedef enum {
    SLOT_FREE = 0,
    SLOT_ASSEMBLING,
    SLOT_QUEUED,
} slot_state_t;

typedef struct {
    uint32_t start;
    uint32_t end;   /* 半开区间 [start, end) */
} range_t;

typedef struct {
    uint8_t *buffer;
    uint32_t frame_key;
    uint32_t expected_size;   /* 0=未见尾包；>0=整帧字节数（来自 M 包 offset+len） */
    uint32_t contiguous_end;
    uint8_t  n_ranges;
    range_t  ranges[MAX_RANGES];
    int64_t  start_ms;
    slot_state_t state;
} slot_t;

struct jpeg_frame_pool {
    slot_t slots[JPEG_FRAME_POOL_SLOT_COUNT];
    uint8_t next_alloc;
    SemaphoreHandle_t mutex;
};

static bool ranges_add_and_update(slot_t *s, uint32_t start, uint32_t end)
{
    if (end <= start) {
        return true;
    }

    range_t tmp[MAX_RANGES + 1];
    uint8_t n = 0;
    bool inserted = false;

    for (uint8_t i = 0; i < s->n_ranges; i++) {
        range_t r = s->ranges[i];
        if (!inserted && end < r.start) {
            if (n >= MAX_RANGES) {
                return false;
            }
            tmp[n++] = (range_t){start, end};
            inserted = true;
        }
        if (!inserted && start <= r.end) {
            if (r.start < start) {
                start = r.start;
            }
            if (r.end > end) {
                end = r.end;
            }
            continue;
        }
        if (n >= MAX_RANGES) {
            return false;
        }
        tmp[n++] = r;
    }
    if (!inserted) {
        if (n >= MAX_RANGES) {
            return false;
        }
        tmp[n++] = (range_t){start, end};
    }

    uint8_t m = 0;
    for (uint8_t i = 0; i < n; i++) {
        if (m == 0 || tmp[i].start > tmp[m - 1].end) {
            tmp[m++] = tmp[i];
        } else if (tmp[i].end > tmp[m - 1].end) {
            tmp[m - 1].end = tmp[i].end;
        }
    }

    s->n_ranges = m;
    memcpy(s->ranges, tmp, sizeof(range_t) * m);

    if (s->n_ranges > 0 && s->ranges[0].start == 0) {
        s->contiguous_end = s->ranges[0].end;
    } else {
        s->contiguous_end = 0;
    }
    return true;
}

static int find_assembling(jpeg_frame_pool_t *p, uint32_t key)
{
    for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
        if (p->slots[i].state == SLOT_ASSEMBLING && p->slots[i].frame_key == key) {
            return i;
        }
    }
    return -1;
}

static int alloc_free(jpeg_frame_pool_t *p)
{
    uint8_t start = p->next_alloc;
    uint8_t i = start;
    do {
        if (p->slots[i].state == SLOT_FREE) {
            p->next_alloc = (i + 1) % JPEG_FRAME_POOL_SLOT_COUNT;
            return i;
        }
        i = (i + 1) % JPEG_FRAME_POOL_SLOT_COUNT;
    } while (i != start);
    return -1;
}

static void init_slot(slot_t *s, uint32_t key)
{
    s->frame_key = key;
    s->expected_size = 0;
    s->contiguous_end = 0;
    s->n_ranges = 0;
    s->start_ms = esp_timer_get_time() / 1000;
    s->state = SLOT_ASSEMBLING;
}

esp_err_t jpeg_frame_pool_create(jpeg_frame_pool_t **out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }

    jpeg_frame_pool_t *p = calloc(1, sizeof(*p));
    if (!p) {
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
        p->slots[i].buffer = heap_caps_malloc(JPEG_FRAME_POOL_MAX_FRAME_SIZE, MALLOC_CAP_SPIRAM);
        if (!p->slots[i].buffer) {
            ESP_LOGE(TAG, "PSRAM alloc fail @%d", i);
            for (int j = 0; j < i; j++) {
                heap_caps_free(p->slots[j].buffer);
            }
            free(p);
            return ESP_ERR_NO_MEM;
        }
    }

    p->mutex = xSemaphoreCreateMutex();
    if (!p->mutex) {
        for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
            heap_caps_free(p->slots[i].buffer);
        }
        free(p);
        return ESP_ERR_NO_MEM;
    }

    *out = p;
    ESP_LOGI(TAG, "pool %d x %d B PSRAM", JPEG_FRAME_POOL_SLOT_COUNT, JPEG_FRAME_POOL_MAX_FRAME_SIZE);
    return ESP_OK;
}

void jpeg_frame_pool_destroy(jpeg_frame_pool_t *pool)
{
    if (!pool) {
        return;
    }
    if (pool->mutex) {
        vSemaphoreDelete(pool->mutex);
    }
    for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
        heap_caps_free(pool->slots[i].buffer);
    }
    free(pool);
}

void jpeg_frame_pool_release(jpeg_frame_pool_t *pool, uint8_t slot_idx)
{
    if (!pool || slot_idx >= JPEG_FRAME_POOL_SLOT_COUNT) {
        return;
    }
    xSemaphoreTake(pool->mutex, portMAX_DELAY);
    pool->slots[slot_idx].state = SLOT_FREE;
    xSemaphoreGive(pool->mutex);
}

void jpeg_frame_pool_cleanup_timeout(jpeg_frame_pool_t *pool)
{
    if (!pool) {
        return;
    }
    int64_t now = esp_timer_get_time() / 1000;
    xSemaphoreTake(pool->mutex, portMAX_DELAY);
    for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
        if (pool->slots[i].state == SLOT_ASSEMBLING &&
            (now - pool->slots[i].start_ms) > (int64_t)JPEG_FRAME_POOL_TIMEOUT_MS) {
            ESP_LOGW(TAG, "frame key=%lu timeout slot %d",
                     (unsigned long)pool->slots[i].frame_key, i);
            pool->slots[i].state = SLOT_FREE;
        }
    }
    xSemaphoreGive(pool->mutex);
}

bool jpeg_frame_pool_write_rtp(jpeg_frame_pool_t *pool,
                               const rtp_jpeg_packet_t *pkt,
                               jpeg_frame_done_t *done)
{
    if (!pool || !pkt || !pkt->payload || pkt->payload_len == 0 || !done) {
        return false;
    }
    memset(done, 0, sizeof(*done));

    const uint32_t frame_key = rtp_hdr_timestamp(&pkt->rtp);
    const uint32_t offset = jpeg_hdr_frag_offset(&pkt->jpeg);
    const size_t len = pkt->payload_len;
    const bool marker = rtp_hdr_marker(&pkt->rtp);

    if (offset + len > JPEG_FRAME_POOL_MAX_FRAME_SIZE) {
        return false;
    }

    xSemaphoreTake(pool->mutex, portMAX_DELAY);

    int64_t now = esp_timer_get_time() / 1000;
    for (int i = 0; i < JPEG_FRAME_POOL_SLOT_COUNT; i++) {
        if (pool->slots[i].state == SLOT_ASSEMBLING &&
            (now - pool->slots[i].start_ms) > (int64_t)JPEG_FRAME_POOL_TIMEOUT_MS) {
            pool->slots[i].state = SLOT_FREE;
        }
    }

    int idx = find_assembling(pool, frame_key);
    if (idx < 0) {
        idx = alloc_free(pool);
        if (idx < 0) {
            xSemaphoreGive(pool->mutex);
            return false;
        }
        init_slot(&pool->slots[idx], frame_key);
    }

    slot_t *s = &pool->slots[idx];
    memcpy(s->buffer + offset, pkt->payload, len);

    if (!ranges_add_and_update(s, offset, offset + (uint32_t)len)) {
        ESP_LOGW(TAG, "range table full, drop frame key=%lu", (unsigned long)frame_key);
        s->state = SLOT_FREE;
        xSemaphoreGive(pool->mutex);
        return false;
    }

    if (marker) {
        s->expected_size = offset + (uint32_t)len;
    }

    bool complete = s->expected_size > 0 &&
                    s->contiguous_end == s->expected_size;

    if (complete) {
        s->state = SLOT_QUEUED;
        done->data = s->buffer;
        done->size = s->expected_size;
        done->slot_idx = (uint8_t)idx;
        xSemaphoreGive(pool->mutex);
        return true;
    }

    xSemaphoreGive(pool->mutex);
    return false;
}
