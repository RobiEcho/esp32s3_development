#include "lvgl_port.h"
#include "st7789_lcd.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"

static const char *TAG = "LVGL";

#define LVGL_TICK_PERIOD_MS          2
#define LVGL_TASK_MAX_DELAY_MS       500
#define LVGL_TASK_MIN_DELAY_MS       (1000 / CONFIG_FREERTOS_HZ)
#define LVGL_TASK_STACK_SIZE         (4 * 1024)
#define LVGL_TASK_PRIORITY           2

static SemaphoreHandle_t s_lvgl_mux = NULL;
static lv_disp_draw_buf_t s_disp_buf;
static lv_disp_drv_t s_disp_drv;
static esp_timer_handle_t s_tick_timer = NULL;
static lv_color_t *s_buf1 = NULL;
static lv_color_t *s_buf2 = NULL;

// DMA 传输完成回调（通知 LVGL 刷新已完成）
static bool _lcd_dma_trans_done_cb(esp_lcd_panel_io_handle_t panel_io, esp_lcd_panel_io_event_data_t *edata, void *user_ctx)
{
    lv_disp_drv_t *drv = (lv_disp_drv_t *)user_ctx;
    if (drv) {
        lv_disp_flush_ready(drv);
    }
    return false;
}

// LVGL 刷新回调
static void _flush_cb(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *color_map)
{
    st7789_lcd_draw_bitmap(area->x1, area->y1, area->x2 + 1, area->y2 + 1, color_map);
}

// LVGL 时钟回调
static void _tick_cb(void *arg)
{
    lv_tick_inc(LVGL_TICK_PERIOD_MS);
}

// LVGL 任务
static void _task(void *arg)
{
    ESP_LOGI(TAG, "Task started");
    uint32_t delay_ms = LVGL_TASK_MIN_DELAY_MS;

    while (1) {
        if (xSemaphoreTake(s_lvgl_mux, portMAX_DELAY) == pdTRUE) {
            delay_ms = lv_timer_handler();
            xSemaphoreGive(s_lvgl_mux);
        }

        if (delay_ms > LVGL_TASK_MAX_DELAY_MS) {
            delay_ms = LVGL_TASK_MAX_DELAY_MS;
        } else if (delay_ms < LVGL_TASK_MIN_DELAY_MS) {
            delay_ms = LVGL_TASK_MIN_DELAY_MS;
        }
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

lv_disp_t *lvgl_port_init(void)
{
    // 初始化 LCD
    st7789_lcd_init();

    lv_init();

    const int hor_res = st7789_lcd_get_h_res();
    const int ver_res = st7789_lcd_get_v_res();
    const size_t px_cnt = (size_t)hor_res * (size_t)ver_res;
    const size_t buf_bytes = px_cnt * sizeof(lv_color_t);

    /* 整屏双缓冲：每块覆盖全屏；放 PSRAM 且 DMA 可访问（约 240*240*2*2 ≈ 230KB） */
    s_buf1 = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    s_buf2 = heap_caps_malloc(buf_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!s_buf1 || !s_buf2) {
        ESP_LOGE(TAG, "Failed to allocate full-screen LVGL buffers (%u bytes each)", (unsigned)buf_bytes);
        free(s_buf1);
        free(s_buf2);
        s_buf1 = NULL;
        s_buf2 = NULL;
        return NULL;
    }
    ESP_LOGI(TAG, "Full-screen double buffer: %dx%d, %u bytes x2", hor_res, ver_res, (unsigned)buf_bytes);

    lv_disp_draw_buf_init(&s_disp_buf, s_buf1, s_buf2, px_cnt);

    // 注册显示驱动
    lv_disp_drv_init(&s_disp_drv);
    s_disp_drv.hor_res = hor_res;
    s_disp_drv.ver_res = ver_res;
    s_disp_drv.flush_cb = _flush_cb;
    s_disp_drv.draw_buf = &s_disp_buf;
    s_disp_drv.full_refresh = 1;  /* 整屏缓冲推荐：每次整屏刷新 */

    lv_disp_t *disp = lv_disp_drv_register(&s_disp_drv);
    if (!disp) {
        ESP_LOGE(TAG, "lv_disp_drv_register failed");
        return NULL;
    }

    // 注册 DMA 完成回调
    if (st7789_lcd_register_trans_done_cb(_lcd_dma_trans_done_cb, &s_disp_drv) != ESP_OK) {
        ESP_LOGE(TAG, "Register LCD trans done cb failed");
        return NULL;
    }

    // 创建 LVGL 时钟定时器
    const esp_timer_create_args_t timer_args = {
        .callback = _tick_cb,
        .name = "lvgl_tick"
    };
    if (esp_timer_create(&timer_args, &s_tick_timer) != ESP_OK ||
        esp_timer_start_periodic(s_tick_timer, LVGL_TICK_PERIOD_MS * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "LVGL tick timer start failed");
        return NULL;
    }

    // 创建 LVGL 互斥锁
    s_lvgl_mux = xSemaphoreCreateMutex();
    if (s_lvgl_mux == NULL) {
        ESP_LOGE(TAG, "Failed to create LVGL mutex");
        return NULL;
    }

    ESP_LOGI(TAG, "Initialized");
    return disp;
}

esp_err_t lvgl_port_start_task(BaseType_t core_id)
{
    if (s_lvgl_mux == NULL) {
        ESP_LOGE(TAG, "LVGL not initialized, call lvgl_port_init() first");
        return ESP_ERR_INVALID_STATE;
    }

    BaseType_t ret;
    if (core_id == tskNO_AFFINITY) {
        ret = xTaskCreate(_task, "lvgl", LVGL_TASK_STACK_SIZE, NULL, LVGL_TASK_PRIORITY, NULL);
    } else {
        ret = xTaskCreatePinnedToCore(_task, "lvgl", LVGL_TASK_STACK_SIZE, NULL, LVGL_TASK_PRIORITY, NULL, core_id);
    }

    if (ret != pdPASS) {
        ESP_LOGE(TAG, "Failed to create LVGL task");
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "LVGL task started (CPU: %s)",
             core_id == tskNO_AFFINITY ? "any" : (core_id == 0 ? "0" : "1"));
    return ESP_OK;
}

bool lvgl_port_lock_mutex(uint32_t timeout_ms)
{
    TickType_t ticks = (timeout_ms == portMAX_DELAY) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_lvgl_mux, ticks) == pdTRUE;
}

void lvgl_port_unlock_mutex(void)
{
    xSemaphoreGive(s_lvgl_mux);
}
