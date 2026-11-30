/*
 * The player's face in the status bar: the Tab5's front camera replaces Doomguy.
 *
 * The SC2356 sensor (driven as SC202CS by esp_cam_sensor, SCCB 0x36 on the system I2C bus,
 * 1-lane MIPI CSI, 24 MHz clock from LEDC on G36) streams 1280x720 RAW8 at 30 fps; the ISP
 * turns it into RGB565 in PSRAM (esp_video, as in M5Stack's Tab5 demo). A low-priority task on
 * core 1 takes a frame every FACE_PERIOD_MS, averages the centre of it into FACE_W x FACE_H
 * cells and maps each cell to the nearest colour of Doom's palette through a 32x32x32 table.
 * The status bar draws that buffer in place of the face (st_stuff.c).
 *
 * Orientation: CAM_ROTATION and CAM_MIRROR say how the sensor's frame is turned relative to
 * the tablet held in landscape. Not checked on the board yet: a coarse ASCII picture of the
 * crop is logged twice after boot to check it.
 */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include "bsp/m5stack_tab5.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_video_device.h"
#include "esp_video_init.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "linux/videodev2.h"

#include "tab5_cam.h"

static const char *TAG = "tab5_cam";

#define CAM_W           1280
#define CAM_H           720
#define NBUF            2
#define FACE_PERIOD_MS  150
/* The face comes from the left half of the picture as shown (where the player's face is when
 * holding the tablet, seen on the board): a 630x666 crop centred on that half. */
#define CELL            18      /* camera pixels per face pixel */
#define FACE_CX         320     /* crop centre, in the frame as shown (1280x720) */
#define FACE_CY         360
#define STEP            3       /* samples every STEP pixels inside a cell */
#define CAM_ROTATION    0       /* 0, 90, 180 or 270: the frame turned to the landscape tablet (90 was a quarter turn too far left, seen on the board) */
#define CAM_MIRROR      1       /* a front camera: mirror, like a mirror */

static uint8_t *lut;                    /* RGB555 -> palette index, 32 KB in PSRAM */
static uint8_t palette[768];
static volatile bool palette_ready;
static uint8_t face[2][FACE_W * FACE_H];
static volatile int face_front = -1;    /* index of the buffer to show, -1 before the first */
static uint8_t *selfie;                 /* SELFIE_W x SELFIE_H, PSRAM */
static uint16_t (*selfie_rgb)[3];
static volatile bool selfie_wanted, selfie_ready;

static void build_lut(void)
{
    lut = heap_caps_malloc(32 * 32 * 32, MALLOC_CAP_SPIRAM);
    if (!lut) {
        return;
    }
    int64_t t0 = esp_timer_get_time();
    for (int c = 0; c < 32 * 32 * 32; c++) {
        int r = ((c >> 10) & 31) * 255 / 31;
        int g = ((c >> 5) & 31) * 255 / 31;
        int b = (c & 31) * 255 / 31;
        int best = 0, best_d = 1 << 30;
        for (int i = 0; i < 256; i++) {
            int dr = r - palette[3 * i], dg = g - palette[3 * i + 1], db = b - palette[3 * i + 2];
            /* weighted: the eye is most sensitive to green */
            int d = 2 * dr * dr + 4 * dg * dg + db * db;
            if (d < best_d) {
                best_d = d;
                best = i;
            }
        }
        lut[c] = best;
    }
    ESP_LOGI(TAG, "palette table built in %lld ms", (esp_timer_get_time() - t0) / 1000);
}

/* Pixel (u, v) of a w x h picture of the landscape tablet, cells of `cell` camera pixels,
 * centred on (cx, cy) of the frame as it is shown (turned and mirrored, 1280x720 at rotation 0)
 * -> top-left of its cell in the camera frame. */
static void cell_origin(int u, int v, int w, int h, int cell, int cx, int cy, int *x, int *y)
{
    int tw = (CAM_ROTATION % 180) ? CAM_H : CAM_W;
    int th = (CAM_ROTATION % 180) ? CAM_W : CAM_H;
    int du = cx - w * cell / 2 + u * cell;          /* in the frame as shown */
    int tv = cy - h * cell / 2 + v * cell;
    int tu = CAM_MIRROR ? tw - cell - du : du;      /* in the turned frame */
    if (tu < 0) tu = 0;
    if (tu > tw - cell) tu = tw - cell;
    if (tv < 0) tv = 0;
    if (tv > th - cell) tv = th - cell;
    switch (CAM_ROTATION) {
    case 90:  *x = tv;                  *y = CAM_H - cell - tu; break;
    case 180: *x = CAM_W - cell - tu;   *y = CAM_H - cell - tv; break;
    case 270: *x = CAM_W - cell - tv;   *y = tu;                break;
    default:  *x = tu;                  *y = tv;                break;
    }
}

/* The centre of the frame as a w x h picture in Doom's palette, contrast stretched. rgb is
 * w * h * 3 words of scratch; grey (optional) gets the luminance before stretching. */
static void make_picture(const uint16_t *frame, uint8_t *out, int w, int h, int cell, int step,
                         int cx, int cy, uint16_t (*rgb)[3], uint8_t *grey)
{
    int lo = 255, hi = 0;
    for (int v = 0; v < h; v++) {
        for (int u = 0; u < w; u++) {
            int x0, y0;
            cell_origin(u, v, w, h, cell, cx, cy, &x0, &y0);
            int r = 0, g = 0, b = 0, n = 0;
            for (int y = y0; y < y0 + cell; y += step) {
                const uint16_t *row = frame + y * CAM_W;
                for (int x = x0; x < x0 + cell; x += step) {
                    uint16_t p = row[x];
                    r += p >> 11;
                    g += (p >> 5) & 63;
                    b += p & 31;
                    n++;
                }
            }
            int k = v * w + u;
            rgb[k][0] = r * 8 / n;      /* 0..255 */
            rgb[k][1] = g * 4 / n;
            rgb[k][2] = b * 8 / n;
            int l = (rgb[k][0] * 3 + rgb[k][1] * 6 + rgb[k][2]) / 10;
            if (l < lo) lo = l;
            if (l > hi) hi = l;
            if (grey) grey[k] = l;
        }
    }
    /* stretch the contrast: indoor pictures come out dull */
    /* grey world: the sensor's own white balance leaves the picture green */
    {
        long sr = 0, sg = 0, sb = 0;
        for (int k = 0; k < w * h; k++) {
            sr += rgb[k][0];
            sg += rgb[k][1];
            sb += rgb[k][2];
        }
        long m = (sr + sg + sb) / 3 + 1;
        int gr = sr ? m * 256 / sr : 256, gg = sg ? m * 256 / sg : 256, gb = sb ? m * 256 / sb : 256;
        lo = 255;
        hi = 0;
        for (int k = 0; k < w * h; k++) {
            int r = rgb[k][0] * gr >> 8, g = rgb[k][1] * gg >> 8, b = rgb[k][2] * gb >> 8;
            rgb[k][0] = r > 255 ? 255 : r;
            rgb[k][1] = g > 255 ? 255 : g;
            rgb[k][2] = b > 255 ? 255 : b;
            int l = (rgb[k][0] * 3 + rgb[k][1] * 6 + rgb[k][2]) / 10;
            if (l < lo) lo = l;
            if (l > hi) hi = l;
        }
    }
    /* at most 2.5x: a flat scene (a wall, a table) must not turn its noise into colours */
    int span = hi - lo < 100 ? 100 : hi - lo;
    if (hi - lo < 100) lo = (lo + hi) / 2 - 50;
    for (int k = 0; k < w * h; k++) {
        int c[3];
        for (int i = 0; i < 3; i++) {
            int s = (rgb[k][i] - lo) * 255 / span;
            c[i] = s < 0 ? 0 : s > 255 ? 255 : s;
        }
        out[k] = lut[(c[0] >> 3) << 10 | (c[1] >> 3) << 5 | (c[2] >> 3)];
    }
}

static void log_ascii(const uint8_t *grey)
{
    static const char ramp[] = " .:-=+*#%@";
    char line[FACE_W + 1];
    ESP_LOGI(TAG, "crop as seen in landscape (dark = ' ', light = '@'):");
    for (int v = 0; v < FACE_H; v += 2) {
        for (int u = 0; u < FACE_W; u++) {
            line[u] = ramp[grey[v * FACE_W + u] * 9 / 255];
        }
        line[FACE_W] = 0;
        ESP_LOGI(TAG, "|%s|", line);
    }
}

static int open_camera(uint8_t *buf[NBUF])
{
    int fd = open(ESP_VIDEO_MIPI_CSI_DEVICE_NAME, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "cannot open %s", ESP_VIDEO_MIPI_CSI_DEVICE_NAME);
        return -1;
    }
    struct v4l2_format fmt = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE};
    const char *step = "G_FMT";
    if (ioctl(fd, VIDIOC_G_FMT, &fmt) != 0) goto fail;
    ESP_LOGI(TAG, "sensor format %" PRIu32 "x%" PRIu32, fmt.fmt.pix.width, fmt.fmt.pix.height);
    step = "size";
    if (fmt.fmt.pix.width != CAM_W || fmt.fmt.pix.height != CAM_H) goto fail;
    ESP_LOGI(TAG, "sensor pixel format %.4s", (const char *)&fmt.fmt.pix.pixelformat);
    /* A fresh request, as M5Stack's demo: the RAW8 line and image sizes must not go along. */
    struct v4l2_format want = {
        .type = V4L2_BUF_TYPE_VIDEO_CAPTURE,
        .fmt = {.pix = {.width = CAM_W, .height = CAM_H, .pixelformat = V4L2_PIX_FMT_RGB565}},
    };
    step = "S_FMT RGB565";
    if (ioctl(fd, VIDIOC_S_FMT, &want) != 0) goto fail;

    struct v4l2_requestbuffers req = {
        .count = NBUF, .type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
    step = "REQBUFS";
    if (ioctl(fd, VIDIOC_REQBUFS, &req) != 0) goto fail;
    for (int i = 0; i < NBUF; i++) {
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP, .index = i};
        step = "QUERYBUF";
        if (ioctl(fd, VIDIOC_QUERYBUF, &b) != 0) goto fail;
        step = "mmap";
        buf[i] = mmap(NULL, b.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd, b.m.offset);
        if (!buf[i] || buf[i] == MAP_FAILED) goto fail;
        step = "QBUF";
        if (ioctl(fd, VIDIOC_QBUF, &b) != 0) goto fail;
    }
    int type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    step = "STREAMON";
    if (ioctl(fd, VIDIOC_STREAMON, &type) != 0) goto fail;
    return fd;
fail:
    ESP_LOGE(TAG, "camera setup failed at %s: errno %d, internal RAM free %u", step, errno,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    close(fd);
    return -1;
}

static void cam_task(void *arg)
{
    uint8_t *buf[NBUF];
    int fd = open_camera(buf);
    if (fd < 0) {
        vTaskDelete(NULL);
        return;
    }
    ESP_LOGI(TAG, "streaming");
    int64_t next = 0, window = esp_timer_get_time();
    int frames = 0, faces = 0, ascii_logged = 0;
    uint32_t face_us = 0;
    static uint8_t grey[FACE_W * FACE_H];

    for (;;) {
        struct v4l2_buffer b = {.type = V4L2_BUF_TYPE_VIDEO_CAPTURE, .memory = V4L2_MEMORY_MMAP};
        if (ioctl(fd, VIDIOC_DQBUF, &b) != 0) {
            ESP_LOGE(TAG, "frame lost");
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        frames++;
        int64_t now = esp_timer_get_time();
        if (!lut && palette_ready) {
            build_lut();
        }
        if (lut && now >= next) {
            next = now + FACE_PERIOD_MS * 1000;
            int back = face_front == 0 ? 1 : 0;
            bool show_ascii = ascii_logged < 2 && now > (ascii_logged ? 20 : 10) * 1000000LL;
            static uint16_t face_rgb[FACE_W * FACE_H][3];
            make_picture((const uint16_t *)buf[b.index], face[back], FACE_W, FACE_H, CELL, STEP,
                         FACE_CX, FACE_CY, face_rgb, show_ascii ? grey : NULL);
            face_front = back;
            faces++;
            face_us += esp_timer_get_time() - now;
            if (show_ascii) {
                log_ascii(grey);
                ascii_logged++;
            }
        }
        if (lut && selfie_wanted && selfie) {
            /* 160x120 from a 640x480 crop, every pixel of each 4x4 cell */
            /* centred like the face (the left half), where the player is: 640x480 fills it */
            make_picture((const uint16_t *)buf[b.index], selfie, SELFIE_W, SELFIE_H, 4, 2,
                         FACE_CX, FACE_CY, selfie_rgb, NULL);
            selfie_wanted = false;
            selfie_ready = true;
            ESP_LOGI(TAG, "death selfie taken");
        }
        ioctl(fd, VIDIOC_QBUF, &b);

        if (now - window >= 10000000) {
            ESP_LOGI(TAG, "camera %d frames, %d faces in 10 s, %" PRIu32 " us per face", frames, faces,
                     faces ? face_us / faces : 0);
            frames = faces = 0;
            face_us = 0;
            window = now;
        }
    }
}

void tab5_cam_clock_init(void)
{
    /* Before the display: the backlight's LEDC timer must then take the same clock source. */
    bsp_cam_osc_init();
}

void tab5_cam_init(void)
{
    static esp_video_init_csi_config_t csi = {
        .sccb_config = {.init_sccb = false, .freq = 400000},
        .reset_pin = -1,
        .pwdn_pin = -1,
    };
    csi.sccb_config.i2c_handle = bsp_i2c_get_handle();
    const esp_video_init_config_t cfg = {.csi = &csi};
    int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_video_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_video_init: %s, no camera face", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "video init in %lld ms", (esp_timer_get_time() - t0) / 1000);
    selfie = heap_caps_malloc(SELFIE_W * SELFIE_H, MALLOC_CAP_SPIRAM);
    selfie_rgb = heap_caps_malloc(SELFIE_W * SELFIE_H * 6, MALLOC_CAP_SPIRAM);
    if (xTaskCreatePinnedToCore(cam_task, "camera", 8192, NULL, 2, NULL, 1) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the camera task");
    }
}

void tab5_cam_set_palette(const unsigned char *playpal)
{
    if (!palette_ready) {
        memcpy(palette, playpal, sizeof(palette));
        palette_ready = true;
    }
}

const unsigned char *tab5_cam_face(void)
{
    int f = face_front;
    return f < 0 ? NULL : face[f];
}

void tab5_cam_request_selfie(void)
{
    selfie_ready = false;
    selfie_wanted = true;
}

const unsigned char *tab5_cam_selfie(void)
{
    return selfie_ready ? selfie : NULL;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
