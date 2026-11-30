// Copyright 2016-2017 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at

//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

/*
 * Tab5 display: Doom's 320x240 8-bit frame goes straight into the panel's own frame buffers.
 *
 *   0. the engine copies its 8-bit frame and palette into a staging buffer and goes on with
 *      the next frame; everything below runs in the display task, on core 1;
 *   1. palette: the CPU turns the 8-bit frame into a 320x240 RGB565 frame;
 *   2. PPA: scales it 3x and rotates it 90 degrees into the hidden DPI frame buffer
 *      (720x1280 portrait, image at rows 160..1119);
 *   3. flip: esp_lcd_panel_draw_bitmap() on that frame buffer only switches the buffer the
 *      DPI scans out, from the next refresh on (no copy).
 *
 * Before drawing into a buffer again, we wait for the end of the first refresh after the
 * last flip: from then on the panel reads the other buffer, so there is no tearing.
 * LVGL is not started at all.
 */

#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/ppa.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_lcd_mipi_dsi.h"
#include "esp_lcd_panel_ops.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "bsp/m5stack_tab5.h"
#include "bsp/display.h"
#include "bsp/touch.h"
#include "spi_lcd.h"
#include "tab5_helpers.h"
#include "tab5_hud.h"

#define DOOM_W TAB5_DOOM_WIDTH
#define DOOM_H TAB5_DOOM_HEIGHT
#define TAB5_SCALE TAB5_DOOM_SCALE
#define PANEL_W 720                               /* native portrait panel */
#define PANEL_H 1280
#define IMAGE_W (DOOM_H * TAB5_SCALE)             /* 720: Doom's height, after rotation */
#define IMAGE_H (DOOM_W * TAB5_SCALE)             /* 960 */
#define IMAGE_Y ((PANEL_H - IMAGE_H) / 2)         /* 160 */
#define FB_SIZE (PANEL_W * PANEL_H * sizeof(uint16_t))
#define NATIVE_SIZE (DOOM_W * DOOM_H * sizeof(uint16_t))
#define FLIP_TIMEOUT_MS 100                       /* a refresh takes ~18 ms */

#if CONFIG_BSP_LCD_DPI_BUFFER_NUMS != 2
#error "the Tab5 display path flips between exactly two DPI frame buffers"
#endif

static const char *TAG = "tab5_lcd";

static esp_lcd_panel_handle_t panel;
static esp_lcd_touch_handle_t touch;
static uint16_t *fb[2];
static int back;                    /* index of the hidden frame buffer */
static uint16_t *native_fb;         /* palette output, PPA input */
static ppa_client_handle_t ppa;
static bool use_ppa;
static SemaphoreHandle_t refresh_sem;
static bool flip_pending;           /* a flip happened and its refresh has not ended yet */

/* Hand-over from the engine (core 0) to the display task (core 1) */
static uint8_t *stage;              /* copy of Doom's 320x240 8-bit frame */
static uint16_t stage_pal[256];     /* and of the palette it was drawn with */
static SemaphoreHandle_t stage_free;
static SemaphoreHandle_t stage_ready;
static volatile uint32_t engine_wait_us, engine_wait_max_us, engine_copy_us;
static uint32_t hud_us;             /* side bands, per frame on average */

/* Counters over 5 s windows */
static int64_t window_start_us;
static int64_t last_send_us;
static uint32_t frames, cpu_frames, ppa_failures, flip_timeouts;
static uint64_t pal_us, scale_us, wait_us, gap_us;
static uint32_t scale_max_us, wait_max_us, gap_max_us;

extern uint16_t lcdpal[256];

static IRAM_ATTR bool on_refresh_done(esp_lcd_panel_handle_t p, esp_lcd_dpi_panel_event_data_t *edata,
                                      void *ctx)
{
    BaseType_t woken = pdFALSE;
    (void)p;
    (void)edata;
    (void)ctx;
    xSemaphoreGiveFromISR(refresh_sem, &woken);
    return woken == pdTRUE;
}

esp_lcd_touch_handle_t spi_lcd_touch(void)
{
    return touch;
}

static void log_stats(int64_t now)
{
    int64_t window = now - window_start_us;

    if (window < 5000000) {
        return;
    }
    uint32_t n = frames ? frames : 1;
    uint32_t fps_x100 = (uint32_t)((uint64_t)frames * 100000000ULL / (uint64_t)window);
    ESP_LOGI(TAG,
             "frames=%" PRIu32 " fps=%" PRIu32 ".%02" PRIu32 " frame=%" PRIu32 "/%" PRIu32
             "us palette=%" PRIu32 "us %s=%" PRIu32 "/%" PRIu32 "us vsync_wait=%" PRIu32 "/%" PRIu32
             "us engine_wait=%" PRIu32 "/%" PRIu32 "us copy=%" PRIu32 "us hud=%" PRIu32 "us"
             " cpu_frames=%" PRIu32 " ppa_fail=%" PRIu32 " flip_timeout=%" PRIu32 " free_int=%u",
             frames, fps_x100 / 100, fps_x100 % 100,
             (uint32_t)(gap_us / n), gap_max_us,
             (uint32_t)(pal_us / n),
             use_ppa ? "ppa" : "cpu_scale", (uint32_t)(scale_us / n), scale_max_us,
             (uint32_t)(wait_us / n), wait_max_us,
             engine_wait_us / n, engine_wait_max_us, engine_copy_us / n, hud_us / n,
             cpu_frames, ppa_failures, flip_timeouts,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    frames = cpu_frames = ppa_failures = flip_timeouts = 0;
    pal_us = scale_us = wait_us = gap_us = 0;
    scale_max_us = wait_max_us = gap_max_us = 0;
    engine_wait_us = engine_wait_max_us = engine_copy_us = 0;
    hud_us = 0;
    window_start_us = now;
}

static bool scale_ppa(uint16_t *dst)
{
    const ppa_srm_oper_config_t config = {
        .in = {
            .buffer = native_fb,
            .pic_w = DOOM_W,
            .pic_h = DOOM_H,
            .block_w = DOOM_W,
            .block_h = DOOM_H,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .out = {
            .buffer = dst,
            .buffer_size = FB_SIZE,
            .pic_w = PANEL_W,
            .pic_h = PANEL_H,
            .block_offset_x = 0,
            .block_offset_y = IMAGE_Y,
            .srm_cm = PPA_SRM_COLOR_MODE_RGB565,
        },
        .rotation_angle = PPA_SRM_ROTATION_ANGLE_90,
        .scale_x = TAB5_SCALE,
        .scale_y = TAB5_SCALE,
        .alpha_update_mode = PPA_ALPHA_NO_CHANGE,
        .mode = PPA_TRANS_MODE_BLOCKING,
    };
    esp_err_t err = ppa_do_scale_rotate_mirror(ppa, &config);

    if (err != ESP_OK) {
        ppa_failures++;
        use_ppa = false;
        ESP_LOGW(TAG, "PPA failed (%s): CPU scaling from now on", esp_err_to_name(err));
        return false;
    }
    return true;
}

/* Kept for the engine's I_StartDisplay: every frame is drawn, Doom's 35 Hz tics pace it. */
bool spi_lcd_frame_due(void)
{
    return true;
}

/* The engine may draw its next frame at once: spi_lcd_send() works on a copy. */
void spi_lcd_wait_finish(void)
{
}

/* Engine side: hand the frame over and return. Blocks only while the display task has not
 * yet taken the previous frame out of the staging buffer. */
void spi_lcd_send(const uint8_t *scr)
{
    if (!panel) {
        return;
    }
    int64_t t0 = esp_timer_get_time();
    xSemaphoreTake(stage_free, portMAX_DELAY);
    int64_t t1 = esp_timer_get_time();
    memcpy(stage, scr, DOOM_W * DOOM_H);
    memcpy(stage_pal, lcdpal, sizeof(stage_pal));
    xSemaphoreGive(stage_ready);

    uint32_t wait = (uint32_t)(t1 - t0);
    engine_wait_us += wait;
    if (wait > engine_wait_max_us) engine_wait_max_us = wait;
    engine_copy_us += (uint32_t)(esp_timer_get_time() - t1);
}

#ifdef TAB5_SCREENSHOT
/* Test build: every 15 s from 15 s, what the screen shows, on the console between SHOT lines,
 * for outils/capture-ecran.py: the palette (P), Doom's 320x240 8-bit frame (G, one line per
 * row) and both side bands at half resolution, run-length coded (L and R, one line per
 * landscape row: count byte + RGB565 pairs). Taken from what the CPU wrote: reading the PPA's
 * output back means invalidating the cache over it, which crashed in a GDMA interrupt. The
 * console only moves about 11 KB/s, so the lines go out one per frame. */
static void b64_line(char tag, const uint8_t *in, int len)
{
    static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    static char out[2048];
    int o = 0;
    out[o++] = tag;
    for (int i = 0; i < len && o < (int)sizeof(out) - 6; i += 3) {
        uint32_t v = in[i] << 16 | (i + 1 < len ? in[i + 1] << 8 : 0) | (i + 2 < len ? in[i + 2] : 0);
        out[o++] = b64[v >> 18 & 63];
        out[o++] = b64[v >> 12 & 63];
        out[o++] = i + 1 < len ? b64[v >> 6 & 63] : '=';
        out[o++] = i + 2 < len ? b64[v & 63] : '=';
    }
    out[o] = 0;
    printf("%s\n", out);
}

static int rle_band(const uint16_t *fb, int lx0, int ly, uint8_t *out)
{
    int o = 0;
    for (int lx = lx0; lx < lx0 + 160;) {
        uint16_t c = fb[tab5_hud_index(lx, ly)];
        int n = 1;
        while (lx + 2 * n < lx0 + 160 && n < 255 && fb[tab5_hud_index(lx + 2 * n, ly)] == c) n++;
        out[o++] = n;
        out[o++] = c & 0xff;
        out[o++] = c >> 8;
        lx += 2 * n;
    }
    return o;
}

static void screenshot(const uint16_t *fb)
{
    static int64_t next = 15000000;
    static int n, line = -1;
    static uint8_t *game;
    static uint16_t pal[256];
    if (line < 0) {
        if (esp_timer_get_time() < next) return;
        next += 15000000;
        if (!game) game = heap_caps_malloc(DOOM_W * DOOM_H, MALLOC_CAP_SPIRAM);
        if (!game) return;
        memcpy(game, stage, DOOM_W * DOOM_H);     /* the frame just drawn, before the engine refills it */
        memcpy(pal, stage_pal, sizeof(pal));
        printf("\nSHOT %d BEGIN\n", n++);
        b64_line('P', (const uint8_t *)pal, sizeof(pal));
        line = 0;
        return;
    }
    if (line < DOOM_H) {
        b64_line('G', game + line * DOOM_W, DOOM_W);
    } else {
        uint8_t buf[3 * 80];
        int ly = (line - DOOM_H) * 2;
        b64_line('L', buf, rle_band(fb, 0, ly, buf));
        b64_line('R', buf, rle_band(fb, 1120, ly, buf));
    }
    if (++line == DOOM_H + 360) {
        printf("SHOT END\n");
        line = -1;
    }
}
#endif

static void display_task(void *arg)
{
    (void)arg;
    for (;;) {
        xSemaphoreTake(stage_ready, portMAX_DELAY);

        int64_t t0 = esp_timer_get_time();
        if (last_send_us) {
            uint32_t gap = (uint32_t)(t0 - last_send_us);
            gap_us += gap;
            if (gap > gap_max_us) gap_max_us = gap;
        }
        last_send_us = t0;

        /* 1. palette, two pixels per 32-bit store; then the engine may refill the stage */
        uint32_t *out = (uint32_t *)native_fb;
        for (size_t i = 0; i < DOOM_W * DOOM_H; i += 2) {
            *out++ = stage_pal[stage[i]] | ((uint32_t)stage_pal[stage[i + 1]] << 16);
        }
        bool stage_given = false;
        if (use_ppa) {
            xSemaphoreGive(stage_free);
            stage_given = true;
        }
        int64_t t1 = esp_timer_get_time();

        /* The hidden buffer may still be on screen until the refresh after the last flip ends. */
        if (flip_pending) {
            if (xSemaphoreTake(refresh_sem, pdMS_TO_TICKS(FLIP_TIMEOUT_MS)) != pdTRUE) {
                flip_timeouts++;
            }
            flip_pending = false;
        }
        int64_t t2 = esp_timer_get_time();

        /* 2. scale and rotate into the hidden buffer */
        uint16_t *dst = fb[back];
        if (use_ppa) {
            if (!scale_ppa(dst)) {
                /* scale_ppa() switched to the CPU for the next frames. This one is lost: the
                 * engine may already be refilling the stage, so it cannot be redrawn from it. */
                continue;
            }
        } else {
            /* Same picture by the CPU: 720x960, rows of 720 = the panel's stride. */
            tab5_scale_rgb565(stage, stage_pal, dst + IMAGE_Y * PANEL_W);
            cpu_frames++;
        }
        if (!stage_given) {
            xSemaphoreGive(stage_free);
        }
        int64_t t3 = esp_timer_get_time();

        int64_t th = esp_timer_get_time();
        tab5_hud_blit(dst);
        hud_us += (uint32_t)(esp_timer_get_time() - th);
        /* 3. flip: the driver writes the cache back and scans this buffer from the next refresh */
        esp_lcd_panel_draw_bitmap(panel, 0, IMAGE_Y, PANEL_W, IMAGE_Y + IMAGE_H, dst + IMAGE_Y * PANEL_W);
        xSemaphoreTake(refresh_sem, 0);     /* forget refreshes that ended before the flip */
        flip_pending = true;
        back ^= 1;

#ifdef TAB5_SCREENSHOT
        screenshot(dst);
#endif
        frames++;
        pal_us += (uint32_t)(t1 - t0);
        uint32_t wait = (uint32_t)(t2 - t1);
        wait_us += wait;
        if (wait > wait_max_us) wait_max_us = wait;
        uint32_t scale = (uint32_t)(t3 - t2);
        scale_us += scale;
        if (scale > scale_max_us) scale_max_us = scale;
        log_stats(esp_timer_get_time());
    }
}

void spi_lcd_init(void)
{
    bsp_lcd_handles_t handles;
    void *fb0 = NULL;
    void *fb1 = NULL;

    printf("tab5_lcd_init()\n");
    refresh_sem = xSemaphoreCreateBinary();
    assert(refresh_sem);

    ESP_ERROR_CHECK(bsp_i2c_init());
    bsp_io_expander_pi4ioe_init(bsp_i2c_get_handle());
    bsp_reset_tp();
    vTaskDelay(pdMS_TO_TICKS(50));

    ESP_ERROR_CHECK(bsp_display_new_detected(&handles));
    panel = handles.panel;
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_get_frame_buffer(panel, 2, &fb0, &fb1));
    fb[0] = fb0;
    fb[1] = fb1;
    /* Black borders, once: frames only ever touch rows IMAGE_Y..IMAGE_Y+IMAGE_H. */
    for (int i = 0; i < 2; i++) {
        memset(fb[i], 0, FB_SIZE);
        esp_cache_msync(fb[i], FB_SIZE, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    back = 1;   /* the driver starts by scanning out buffer 0 */

    const esp_lcd_dpi_panel_event_callbacks_t cbs = {
        .on_refresh_done = on_refresh_done,
    };
    ESP_ERROR_CHECK(esp_lcd_dpi_panel_register_event_callbacks(panel, &cbs, NULL));

    if (bsp_touch_new_detected(&touch) != ESP_OK) {
        touch = NULL;
        ESP_LOGW(TAG, "no touchscreen: touch controls disabled");
    }

    bsp_display_brightness_set(100);
    bsp_display_backlight_on();

    size_t align = CONFIG_CACHE_L2_CACHE_LINE_SIZE > CONFIG_CACHE_L1_CACHE_LINE_SIZE
                       ? CONFIG_CACHE_L2_CACHE_LINE_SIZE : CONFIG_CACHE_L1_CACHE_LINE_SIZE;
    native_fb = heap_caps_aligned_calloc(align, 1, NATIVE_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    assert(native_fb);
    stage = heap_caps_malloc(DOOM_W * DOOM_H, MALLOC_CAP_SPIRAM);
    stage_free = xSemaphoreCreateBinary();
    stage_ready = xSemaphoreCreateBinary();
    assert(stage && stage_free && stage_ready);
    xSemaphoreGive(stage_free);

#if CONFIG_HW_TAB5_PPA_ENA
    const ppa_client_config_t ppa_config = {
        .oper_type = PPA_OPERATION_SRM,
        .max_pending_trans_num = 1,
        /* The panel scans out of the same PSRAM: shorter bursts leave it room. */
        .data_burst_length = PPA_DATA_BURST_LENGTH_32,
    };
    esp_err_t err = ppa_register_client(&ppa_config, &ppa);
    use_ppa = (err == ESP_OK);
    if (!use_ppa) {
        ESP_LOGW(TAG, "PPA client registration failed (%s): CPU scaling", esp_err_to_name(err));
    }
#endif

    /* Core 1, below the sound task (6): a late frame is better than a gap in the sound. */
    if (xTaskCreatePinnedToCore(display_task, "display", 8192, NULL, 4, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "could not start the display task");
        panel = NULL;
        return;
    }

    window_start_us = esp_timer_get_time();
    ESP_LOGI(TAG, "Tab5 display ready: Doom %dx%d -> %dx%d at row %d, two DPI buffers flipped at "
             "refresh end, scaler=%s, no LVGL",
             DOOM_W, DOOM_H, IMAGE_W, IMAGE_H, IMAGE_Y, use_ppa ? "PPA" : "CPU");
}

#else

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "driver/spi_master.h"
#include "soc/gpio_struct.h"
#include "driver/gpio.h"
#include "esp_heap_alloc_caps.h"

#if 0
#define PIN_NUM_MISO 25
#define PIN_NUM_MOSI 23
#define PIN_NUM_CLK  19
#define PIN_NUM_CS   22
#define PIN_NUM_DC   21
#define PIN_NUM_RST  18
#define PIN_NUM_BCKL 5
#else
#define PIN_NUM_MOSI CONFIG_HW_LCD_MOSI_GPIO
#define PIN_NUM_CLK  CONFIG_HW_LCD_CLK_GPIO
#define PIN_NUM_CS   CONFIG_HW_LCD_CS_GPIO
#define PIN_NUM_DC   CONFIG_HW_LCD_DC_GPIO
#define PIN_NUM_RST  CONFIG_HW_LCD_RESET_GPIO
#define PIN_NUM_BCKL CONFIG_HW_LCD_BL_GPIO
#endif

//You want this, especially at higher framerates. The 2nd buffer is allocated in iram anyway, so isn't really in the way.
#define DOUBLE_BUFFER


/*
 The LCD needs a bunch of command/argument values to be initialized. They are stored in this struct.
*/
typedef struct {
    uint8_t cmd;
    uint8_t data[16];
    uint8_t databytes; //No of data in data; bit 7 = delay after set; 0xFF = end of cmds.
} ili_init_cmd_t;


#if (CONFIG_HW_LCD_TYPE == 1)

static const ili_init_cmd_t ili_init_cmds[]={
    {0x36, {(1<<5)|(1<<6)}, 1},
    {0x3A, {0x55}, 1},
    {0xB2, {0x0c, 0x0c, 0x00, 0x33, 0x33}, 5},
    {0xB7, {0x45}, 1},
    {0xBB, {0x2B}, 1},
    {0xC0, {0x2C}, 1},
    {0xC2, {0x01, 0xff}, 2},
    {0xC3, {0x11}, 1},
    {0xC4, {0x20}, 1},
    {0xC6, {0x0f}, 1},
    {0xD0, {0xA4, 0xA1}, 1},
    {0xE0, {0xD0, 0x00, 0x05, 0x0E, 0x15, 0x0D, 0x37, 0x43, 0x47, 0x09, 0x15, 0x12, 0x16, 0x19}, 14},
    {0xE1, {0xD0, 0x00, 0x05, 0x0D, 0x0C, 0x06, 0x2D, 0x44, 0x40, 0x0E, 0x1C, 0x18, 0x16, 0x19}, 14},
    {0x11, {0}, 0x80},
    {0x29, {0}, 0x80},
    {0, {0}, 0xff}
};

#endif

#if (CONFIG_HW_LCD_TYPE == 0)


static const ili_init_cmd_t ili_init_cmds[]={
    {0xCF, {0x00, 0x83, 0X30}, 3},
    {0xED, {0x64, 0x03, 0X12, 0X81}, 4},
    {0xE8, {0x85, 0x01, 0x79}, 3},
    {0xCB, {0x39, 0x2C, 0x00, 0x34, 0x02}, 5},
    {0xF7, {0x20}, 1},
    {0xEA, {0x00, 0x00}, 2},
    {0xC0, {0x26}, 1},
    {0xC1, {0x11}, 1},
    {0xC5, {0x35, 0x3E}, 2},
    {0xC7, {0xBE}, 1},
    {0x36, {0x28}, 1},
    {0x3A, {0x55}, 1},
    {0xB1, {0x00, 0x1B}, 2},
    {0xF2, {0x08}, 1},
    {0x26, {0x01}, 1},
    {0xE0, {0x1F, 0x1A, 0x18, 0x0A, 0x0F, 0x06, 0x45, 0X87, 0x32, 0x0A, 0x07, 0x02, 0x07, 0x05, 0x00}, 15},
    {0XE1, {0x00, 0x25, 0x27, 0x05, 0x10, 0x09, 0x3A, 0x78, 0x4D, 0x05, 0x18, 0x0D, 0x38, 0x3A, 0x1F}, 15},
    {0x2A, {0x00, 0x00, 0x00, 0xEF}, 4},
    {0x2B, {0x00, 0x00, 0x01, 0x3f}, 4}, 
    {0x2C, {0}, 0},
    {0xB7, {0x07}, 1},
    {0xB6, {0x0A, 0x82, 0x27, 0x00}, 4},
    {0x11, {0}, 0x80},
    {0x29, {0}, 0x80},
    {0, {0}, 0xff},
};

#endif

static spi_device_handle_t spi;


//Send a command to the ILI9341. Uses spi_device_transmit, which waits until the transfer is complete.
void ili_cmd(spi_device_handle_t spi, const uint8_t cmd) 
{
    esp_err_t ret;
    spi_transaction_t t;
    memset(&t, 0, sizeof(t));       //Zero out the transaction
    t.length=8;                     //Command is 8 bits
    t.tx_buffer=&cmd;               //The data is the cmd itself
    t.user=(void*)0;                //D/C needs to be set to 0
    ret=spi_device_transmit(spi, &t);  //Transmit!
    assert(ret==ESP_OK);            //Should have had no issues.
}

//Send data to the ILI9341. Uses spi_device_transmit, which waits until the transfer is complete.
void ili_data(spi_device_handle_t spi, const uint8_t *data, int len) 
{
    esp_err_t ret;
    spi_transaction_t t;
    if (len==0) return;             //no need to send anything
    memset(&t, 0, sizeof(t));       //Zero out the transaction
    t.length=len*8;                 //Len is in bytes, transaction length is in bits.
    t.tx_buffer=data;               //Data
    t.user=(void*)1;                //D/C needs to be set to 1
    ret=spi_device_transmit(spi, &t);  //Transmit!
    assert(ret==ESP_OK);            //Should have had no issues.
}

//This function is called (in irq context!) just before a transmission starts. It will
//set the D/C line to the value indicated in the user field.
void ili_spi_pre_transfer_callback(spi_transaction_t *t) 
{
    int dc=(int)t->user;
    gpio_set_level(PIN_NUM_DC, dc);
}

//Initialize the display
void ili_init(spi_device_handle_t spi) 
{
    int cmd=0;
    //Initialize non-SPI GPIOs
    gpio_set_direction(PIN_NUM_DC, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_NUM_RST, GPIO_MODE_OUTPUT);
    gpio_set_direction(PIN_NUM_BCKL, GPIO_MODE_OUTPUT);

    //Reset the display
    gpio_set_level(PIN_NUM_RST, 0);
    vTaskDelay(100 / portTICK_RATE_MS);
    gpio_set_level(PIN_NUM_RST, 1);
    vTaskDelay(100 / portTICK_RATE_MS);

    //Send all the commands
    while (ili_init_cmds[cmd].databytes!=0xff) {
        uint8_t dmdata[16];
        ili_cmd(spi, ili_init_cmds[cmd].cmd);
        //Need to copy from flash to DMA'able memory
        memcpy(dmdata, ili_init_cmds[cmd].data, 16);
        ili_data(spi, dmdata, ili_init_cmds[cmd].databytes&0x1F);
        if (ili_init_cmds[cmd].databytes&0x80) {
            vTaskDelay(100 / portTICK_RATE_MS);
        }
        cmd++;
    }

    ///Enable backlight
#if CONFIG_HW_INV_BL
    gpio_set_level(PIN_NUM_BCKL, 0);
#else
    gpio_set_level(PIN_NUM_BCKL, 1);
#endif

}


static void send_header_start(spi_device_handle_t spi, int xpos, int ypos, int w, int h)
{
    esp_err_t ret;
    int x;
    //Transaction descriptors. Declared static so they're not allocated on the stack; we need this memory even when this
    //function is finished because the SPI driver needs access to it even while we're already calculating the next line.
    static spi_transaction_t trans[5];

    //In theory, it's better to initialize trans and data only once and hang on to the initialized
    //variables. We allocate them on the stack, so we need to re-init them each call.
    for (x=0; x<5; x++) {
        memset(&trans[x], 0, sizeof(spi_transaction_t));
        if ((x&1)==0) {
            //Even transfers are commands
            trans[x].length=8;
            trans[x].user=(void*)0;
        } else {
            //Odd transfers are data
            trans[x].length=8*4;
            trans[x].user=(void*)1;
        }
        trans[x].flags=SPI_TRANS_USE_TXDATA;
    }
    trans[0].tx_data[0]=0x2A;           //Column Address Set
    trans[1].tx_data[0]=xpos>>8;              //Start Col High
    trans[1].tx_data[1]=xpos;              //Start Col Low
    trans[1].tx_data[2]=(xpos+w-1)>>8;       //End Col High
    trans[1].tx_data[3]=(xpos+w-1)&0xff;     //End Col Low
    trans[2].tx_data[0]=0x2B;           //Page address set
    trans[3].tx_data[0]=ypos>>8;        //Start page high
    trans[3].tx_data[1]=ypos&0xff;      //start page low
    trans[3].tx_data[2]=(ypos+h-1)>>8;    //end page high
    trans[3].tx_data[3]=(ypos+h-1)&0xff;  //end page low
    trans[4].tx_data[0]=0x2C;           //memory write

    //Queue all transactions.
    for (x=0; x<5; x++) {
        ret=spi_device_queue_trans(spi, &trans[x], portMAX_DELAY);
        assert(ret==ESP_OK);
    }

    //When we are here, the SPI driver is busy (in the background) getting the transactions sent. That happens
    //mostly using DMA, so the CPU doesn't have much to do here. We're not going to wait for the transaction to
    //finish because we may as well spend the time calculating the next line. When that is done, we can call
    //send_line_finish, which will wait for the transfers to be done and check their status.
}


void send_header_cleanup(spi_device_handle_t spi) 
{
    spi_transaction_t *rtrans;
    esp_err_t ret;
    //Wait for all 5 transactions to be done and get back the results.
    for (int x=0; x<5; x++) {
        ret=spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
        assert(ret==ESP_OK);
        //We could inspect rtrans now if we received any info back. The LCD is treated as write-only, though.
    }
}


#ifndef DOUBLE_BUFFER
volatile static uint16_t *currFbPtr=NULL;
#else
//Warning: This gets squeezed into IRAM.
static uint32_t *currFbPtr=NULL;
#endif
SemaphoreHandle_t dispSem = NULL;
SemaphoreHandle_t dispDoneSem = NULL;

#define NO_SIM_TRANS 5 //Amount of SPI transfers to queue in parallel
#define MEM_PER_TRANS 1024*3 //in 16-bit words

extern uint16_t lcdpal[256];

bool spi_lcd_frame_due(void)
{
    return true;
}

void IRAM_ATTR displayTask(void *arg) {
	int x, i;
	int idx=0;
	int inProgress=0;
	static uint16_t *dmamem[NO_SIM_TRANS];
	spi_transaction_t trans[NO_SIM_TRANS];
	spi_transaction_t *rtrans;

    esp_err_t ret;
    spi_bus_config_t buscfg={
        .miso_io_num=-1,
        .mosi_io_num=PIN_NUM_MOSI,
        .sclk_io_num=PIN_NUM_CLK,
        .quadwp_io_num=-1,
        .quadhd_io_num=-1,
        .max_transfer_sz=(MEM_PER_TRANS*2)+16
    };
    spi_device_interface_config_t devcfg={
        .clock_speed_hz=26000000,               //Clock out at 26 MHz. Yes, that's heavily overclocked.
        .mode=0,                                //SPI mode 0
        .spics_io_num=PIN_NUM_CS,               //CS pin
        .queue_size=NO_SIM_TRANS,               //We want to be able to queue this many transfers
        .pre_cb=ili_spi_pre_transfer_callback,  //Specify pre-transfer callback to handle D/C line
    };

	printf("*** Display task starting.\n");

    //Initialize the SPI bus
    ret=spi_bus_initialize(HSPI_HOST, &buscfg, 1);
    assert(ret==ESP_OK);
    //Attach the LCD to the SPI bus
    ret=spi_bus_add_device(HSPI_HOST, &devcfg, &spi);
    assert(ret==ESP_OK);
    //Initialize the LCD
    ili_init(spi);

	//We're going to do a fair few transfers in parallel. Set them all up.
	for (x=0; x<NO_SIM_TRANS; x++) {
		dmamem[x]=pvPortMallocCaps(MEM_PER_TRANS*2, MALLOC_CAP_DMA);
		assert(dmamem[x]);
		memset(&trans[x], 0, sizeof(spi_transaction_t));
		trans[x].length=MEM_PER_TRANS*2;
		trans[x].user=(void*)1;
		trans[x].tx_buffer=&dmamem[x];
	}
	xSemaphoreGive(dispDoneSem);

	while(1) {
		xSemaphoreTake(dispSem, portMAX_DELAY);
//		printf("Display task: frame.\n");
#ifndef DOUBLE_BUFFER
		uint8_t *myData=(uint8_t*)currFbPtr;
#endif

		send_header_start(spi, 0, 0, 320, 240);
		send_header_cleanup(spi);
		for (x=0; x<320*240; x+=MEM_PER_TRANS) {
#ifdef DOUBLE_BUFFER
			for (i=0; i<MEM_PER_TRANS; i+=4) {
				uint32_t d=currFbPtr[(x+i)/4];
				dmamem[idx][i+0]=lcdpal[(d>>0)&0xff];
				dmamem[idx][i+1]=lcdpal[(d>>8)&0xff];
				dmamem[idx][i+2]=lcdpal[(d>>16)&0xff];
				dmamem[idx][i+3]=lcdpal[(d>>24)&0xff];
			}
#else
			for (i=0; i<MEM_PER_TRANS; i++) {
				dmamem[idx][i]=lcdpal[myData[i]];
			}
			myData+=MEM_PER_TRANS;
#endif
			trans[idx].length=MEM_PER_TRANS*16;
			trans[idx].user=(void*)1;
			trans[idx].tx_buffer=dmamem[idx];
			ret=spi_device_queue_trans(spi, &trans[idx], portMAX_DELAY);
			assert(ret==ESP_OK);

			idx++;
			if (idx>=NO_SIM_TRANS) idx=0;

			if (inProgress==NO_SIM_TRANS-1) {
				ret=spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
				assert(ret==ESP_OK);
			} else {
				inProgress++;
			}
		}
#ifndef DOUBLE_BUFFER
		xSemaphoreGive(dispDoneSem);
#endif
		while(inProgress) {
			ret=spi_device_get_trans_result(spi, &rtrans, portMAX_DELAY);
			assert(ret==ESP_OK);
			inProgress--;
		}
	}
}

#include    <xtensa/config/core.h>
#include    <xtensa/corebits.h>
#include    <xtensa/config/system.h>
#include    <xtensa/simcall.h>

void spi_lcd_wait_finish() {
#ifndef DOUBLE_BUFFER
	xSemaphoreTake(dispDoneSem, portMAX_DELAY);
#endif
}

void spi_lcd_send(const uint8_t *scr) {
#ifdef DOUBLE_BUFFER
	memcpy(currFbPtr, scr, 320*240);
	//Theoretically, also should double-buffer the lcdpal array... ahwell.
#else
	currFbPtr=(uint16_t *)scr;
#endif
	xSemaphoreGive(dispSem);
}

void spi_lcd_init() {
	printf("spi_lcd_init()\n");
    dispSem=xSemaphoreCreateBinary();
    dispDoneSem=xSemaphoreCreateBinary();
#ifdef DOUBLE_BUFFER
	currFbPtr=pvPortMallocCaps(320*240, MALLOC_CAP_32BIT);
#endif
#if CONFIG_FREERTOS_UNICORE
	xTaskCreatePinnedToCore(&displayTask, "display", 6000, NULL, 6, NULL, 0);
#else
	xTaskCreatePinnedToCore(&displayTask, "display", 6000, NULL, 6, NULL, 1);
#endif
}
#endif
