/*
 * The bands beside the game (tablet in landscape, 160 pixels on each side of the 960x720 image),
 * and the death selfie.
 *
 * Engine side (core 0, tab5_hud_frame): every 200 ms, a 76x76 mini-map around the player, map
 * turning so that the player always faces up, from the lines the automap would show (seen, or
 * all with the computer map); every second, the RX8130 clock and the INA226 battery monitor,
 * both only read. The result goes into one of two hud_t, then becomes the current one.
 *
 * Display side (core 1, tab5_hud_blit): each DPI frame buffer remembers which hud_t it shows;
 * when a newer one is there, the left band is redrawn in it (mini-map at 2x) and written back
 * from the cache. The right band (buttons) never changes: drawn once in each buffer.
 */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

/* PrBoom's headers first: its boolean enum must come before stdbool's macros */
#include "doomstat.h"
#include "d_player.h"
#include "r_state.h"
#include "tables.h"

#include <stdio.h>
#include <string.h>

#include "bsp/m5stack_tab5.h"
#include "driver/i2c_master.h"
#include "esp_cache.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "font8x8_basic.h"
#include "gamepad.h"
#include "tab5_cam.h"
#include "tab5_hud.h"
#include "tab5_imu.h"
#include "tab5_sound.h"

static const char *TAG = "tab5_hud";

#define MAP_N       76          /* mini-map pixels, drawn at 2x */
#define MAP_SCALE   5           /* map units per mini-map pixel, as a shift: 32 */
#define LEFT_ROWS   340         /* landscape rows of the left band that change */

enum { M_BLACK, M_WALL, M_STEP, M_FLAT, M_PLAYER, M_SECRET };
static const uint16_t map_rgb[] = {
    [M_BLACK] = 0x0000, [M_WALL] = 0xC800, [M_STEP] = 0x9A60,
    [M_FLAT] = 0x4A69, [M_PLAYER] = 0x07E0, [M_SECRET] = 0xF81F,
};

typedef struct {
    uint8_t map[MAP_N * MAP_N];
    char clock[8];
    char battery[12];
    char power[16];
    char sound[12];
    char gyro[12];
    bool in_level;
} hud_t;

static hud_t hud[2];
static volatile int hud_seq;            /* hud[hud_seq & 1] is the current one */
static int fb_seq[2] = {-1, -1};        /* what each frame buffer shows */
static uint16_t *fbs[2];

static i2c_master_dev_handle_t rtc, ina;

/* ------------------------------------------------------------------ engine side */

static int bcd(uint8_t v)
{
    return (v >> 4) * 10 + (v & 15);
}

static void read_clock(hud_t *h)
{
    uint8_t reg = 0x10, t[7];
    if (rtc && i2c_master_transmit_receive(rtc, &reg, 1, t, 7, 20) == ESP_OK) {
        int hh = bcd(t[2] & 0x3f), mm = bcd(t[1] & 0x7f), year = bcd(t[6]);
        static bool logged;
        if (!logged) {
            ESP_LOGI(TAG, "RX8130 raw: %02x %02x %02x %02x %02x %02x %02x", t[0], t[1], t[2], t[3],
                     t[4], t[5], t[6]);
            logged = true;
        }
        /* never set: it counts from 2000-01-01 00:00 at power-up */
        bool bcd_ok = (t[1] & 0x0f) < 10 && (t[2] & 0x0f) < 10 && (t[6] & 0x0f) < 10 && (t[6] >> 4) < 10;
        if (bcd_ok && hh < 24 && mm < 60 && year >= 25) {
            snprintf(h->clock, sizeof(h->clock), "%02d:%02d", hh, mm);
            return;
        }
    }
    strcpy(h->clock, "--:--");
}

static bool ina_read(uint8_t reg, int16_t *v)
{
    uint8_t b[2];
    if (!ina || i2c_master_transmit_receive(ina, &reg, 1, b, 2, 20) != ESP_OK) {
        return false;
    }
    *v = (int16_t)(b[0] << 8 | b[1]);
    return true;
}

static void read_battery(hud_t *h)
{
    int16_t bus, shunt;
    if (!ina_read(0x02, &bus) || !ina_read(0x01, &shunt)) {
        strcpy(h->battery, "BAT ?");
        h->power[0] = 0;
        return;
    }
    int mv = (uint16_t)bus * 125 / 100;             /* 1.25 mV per bit */
    int ma = shunt * 25 / 10 / 5;                   /* 2.5 uV per bit, 5 mOhm shunt */
    if (mv < 5000) {
        strcpy(h->battery, "NO BAT");
    } else {
        /* 2S Li-ion (NP-F550): 6.4 V empty, 8.4 V full, about linear in between */
        int pct = (mv - 6400) / 20;
        pct = pct < 0 ? 0 : pct > 100 ? 100 : pct;
        snprintf(h->battery, sizeof(h->battery), "BAT %d%%", pct);
    }
    snprintf(h->power, sizeof(h->power), "%d.%02dV %+d.%dA", mv / 1000, mv % 1000 / 10, ma / 1000,
             (ma < 0 ? -ma : ma) % 1000 / 100);
}

static void plot(uint8_t *m, int x, int y, uint8_t c)
{
    if ((unsigned)x < MAP_N && (unsigned)y < MAP_N) m[y * MAP_N + x] = c;
}

/* Liang-Barsky against the square, then Bresenham */
static void line(uint8_t *m, int x0, int y0, int x1, int y1, uint8_t c)
{
    float t0 = 0, t1 = 1, dx = x1 - x0, dy = y1 - y0;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {x0, MAP_N - 1 - x0, y0, MAP_N - 1 - y0};
    for (int i = 0; i < 4; i++) {
        if (p[i] == 0) {
            if (q[i] < 0) return;
        } else {
            float r = q[i] / p[i];
            if (p[i] < 0) {
                if (r > t1) return;
                if (r > t0) t0 = r;
            } else {
                if (r < t0) return;
                if (r < t1) t1 = r;
            }
        }
    }
    int ax = x0 + t0 * dx, ay = y0 + t0 * dy, bx = x0 + t1 * dx, by = y0 + t1 * dy;
    int sx = ax < bx ? 1 : -1, sy = ay < by ? 1 : -1;
    int ex = bx > ax ? bx - ax : ax - bx, ey = -(by > ay ? by - ay : ay - by), err = ex + ey;
    for (;;) {
        plot(m, ax, ay, c);
        if (ax == bx && ay == by) break;
        int e2 = 2 * err;
        if (e2 >= ey) { err += ey; ax += sx; }
        if (e2 <= ex) { err += ex; ay += sy; }
    }
}

static void build_map(hud_t *h)
{
    memset(h->map, M_BLACK, sizeof(h->map));
    player_t *p = &players[consoleplayer];
    h->in_level = gamestate == GS_LEVEL && p->mo;
    if (!h->in_level) {
        return;
    }
    int px = p->mo->x >> FRACBITS, py = p->mo->y >> FRACBITS;
    int fa = p->mo->angle >> ANGLETOFINESHIFT;
    int s = finesine[fa], c = finecosine[fa];   /* FRACUNIT = 1.0 */
    int range = (MAP_N << MAP_SCALE) * 3 / 4;   /* farther than any corner */
    bool all = p->powers[pw_allmap] != 0;

    for (int i = 0; i < numlines; i++) {
        const line_t *l = &lines[i];
        if (l->flags & ML_DONTDRAW) continue;
        if (!(l->flags & ML_MAPPED) && !all) continue;
        int x[2] = {l->v1->x >> FRACBITS, l->v2->x >> FRACBITS};
        int y[2] = {l->v1->y >> FRACBITS, l->v2->y >> FRACBITS};
        if ((x[0] < px - range && x[1] < px - range) || (x[0] > px + range && x[1] > px + range) ||
            (y[0] < py - range && y[1] < py - range) || (y[0] > py + range && y[1] > py + range)) {
            continue;
        }
        int sxy[2][2];
        for (int k = 0; k < 2; k++) {
            /* player's right = screen right, player's front = screen up */
            long dx = x[k] - px, dy = y[k] - py;
            long rx = (dx * s - dy * c) >> FRACBITS;
            long fy = (dx * c + dy * s) >> FRACBITS;
            sxy[k][0] = MAP_N / 2 + (int)(rx >> MAP_SCALE);
            sxy[k][1] = MAP_N / 2 - (int)(fy >> MAP_SCALE);
        }
        uint8_t col = !l->backsector ? M_WALL
                    : (l->flags & ML_SECRET) ? M_WALL
                    : l->backsector->floorheight != l->frontsector->floorheight ? M_STEP : M_FLAT;
        line(h->map, sxy[0][0], sxy[0][1], sxy[1][0], sxy[1][1], col);
    }
    /* the player: an arrow pointing up */
    for (int k = 0; k < 5; k++) {
        plot(h->map, MAP_N / 2, MAP_N / 2 - 2 + k, M_PLAYER);
        if (k < 3) {
            plot(h->map, MAP_N / 2 - k, MAP_N / 2 - 2 + k, M_PLAYER);
            plot(h->map, MAP_N / 2 + k, MAP_N / 2 - 2 + k, M_PLAYER);
        }
    }
}

/* -------------------------------------------------------------- the death selfie */

static void selfie_text(uint8_t *screen, int x, int y, const char *s, uint8_t col)
{
    for (; *s; s++, x += 16) {
        const unsigned char *g = font8x8_basic[(unsigned char)*s & 0x7f];
        for (int r = 0; r < 16; r++)
            for (int k = 0; k < 16; k++)
                if (g[r / 2] & (1 << (k / 2)) && x + k < 320 && y + r < 240)
                    screen[(y + r) * 320 + x + k] = col;
    }
}

static void death_selfie(uint8_t *screen)
{
    static bool requested;
    const player_t *p = &players[consoleplayer];
    bool dead = gamestate == GS_LEVEL && p->playerstate == PST_DEAD;
#ifdef TAB5_SCREENSHOT
    int64_t t = esp_timer_get_time() / 1000000;
    if (t >= 13 && t < 40) dead = true;     /* test build: show it without dying */
#endif
    if (!dead) {
        requested = false;
        return;
    }
    if (!requested) {
        tab5_cam_request_selfie();
        requested = true;
    }
    const uint8_t *img = tab5_cam_selfie();
    if (!img) return;
    /* 160x120 in the middle of the view, a red frame, the caption under it */
    const int x0 = 80, y0 = 24;
    for (int y = -3; y < SELFIE_H + 3; y++)
        for (int x = -3; x < SELFIE_W + 3; x++)
            screen[(y0 + y) * 320 + x0 + x] =
                (x < 0 || y < 0 || x >= SELFIE_W || y >= SELFIE_H) ? 176 : img[y * SELFIE_W + x];
    selfie_text(screen, 160 - 4 * 16, y0 + SELFIE_H + 8, "YOU DIED", 176);
}

void tab5_hud_frame(uint8_t *screen)
{
    static int64_t next_map, next_slow;
    int64_t now = esp_timer_get_time();

    death_selfie(screen);
    if (now < next_map) return;
    next_map = now + 200000;

    int seq = hud_seq;
    hud_t *h = &hud[(seq + 1) & 1];
    *h = hud[seq & 1];                  /* keeps clock and battery between slow reads */
    build_map(h);
    if (now >= next_slow) {
        next_slow = now + 1000000;
        read_clock(h);
        read_battery(h);
    }
    int lvl = tab5_sound_level();
    if (lvl) snprintf(h->sound, sizeof(h->sound), "VOL %d", lvl);
    else strcpy(h->sound, "MUTED");
    snprintf(h->gyro, sizeof(h->gyro), "%s", tab5_imu_status());
    hud_seq = seq + 1;
}

void tab5_hud_init(void)
{
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    const i2c_device_config_t rtc_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x32, .scl_speed_hz = 400000};
    const i2c_device_config_t ina_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x41, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &rtc_cfg, &rtc) != ESP_OK) rtc = NULL;
    if (i2c_master_bus_add_device(bus, &ina_cfg, &ina) != ESP_OK) ina = NULL;
    read_clock(&hud[0]);
    read_battery(&hud[0]);
    strcpy(hud[0].sound, "MUTED");
    ESP_LOGI(TAG, "clock %s, %s %s (both only read)", hud[0].clock, hud[0].battery, hud[0].power);
}

/* ------------------------------------------------------------------ display side */

/* The left band's changing part, rendered once per new hud_t in portrait layout: scratch row r
 * is panel row 1120 + r (landscape column 159 - r), scratch column = landscape row. */
#define SCR_ROWS 160
static uint16_t *scratch;
static int scratch_seq = -1;

static inline void sput(int lx, int ly, uint16_t c)
{
    if ((unsigned)lx < 160 && (unsigned)ly < LEFT_ROWS) scratch[(159 - lx) * LEFT_ROWS + ly] = c;
}

static void put(uint16_t *fb, int lx, int ly, uint16_t c)
{
    if ((unsigned)lx < 1280 && (unsigned)ly < 720) fb[tab5_hud_index(lx, ly)] = c;
}

static void stext(int lx, int ly, const char *s, int scale, uint16_t c)
{
    for (; *s; s++, lx += 8 * scale) {
        const unsigned char *g = font8x8_basic[(unsigned char)*s & 0x7f];
        /* landscape rows are scratch columns: inner loop along them */
        for (int k = 0; k < 8 * scale; k++)
            for (int r = 0; r < 8 * scale; r++)
                if (g[r / scale] & (1 << (k / scale))) sput(lx + k, ly + r, c);
    }
}

static void stext_centred(int ly, const char *s, int scale, uint16_t c)
{
    stext((160 - (int)strlen(s) * 8 * scale) / 2, ly, s, scale, c);
}

static void text(uint16_t *fb, int lx, int ly, const char *s, int scale, uint16_t c)
{
    for (; *s; s++, lx += 8 * scale) {
        const unsigned char *g = font8x8_basic[(unsigned char)*s & 0x7f];
        for (int r = 0; r < 8 * scale; r++)
            for (int k = 0; k < 8 * scale; k++)
                if (g[r / scale] & (1 << (k / scale))) put(fb, lx + k, ly + r, c);
    }
}

static const struct { const char *label; int mask; } buttons[6] = {
    {"ESC", TAB5_BTN_ESCAPE}, {"MAP", TAB5_BTN_MAP}, {"WPN", TAB5_BTN_WEAPON},
    {"USE", TAB5_BTN_USE},    {"RUN", TAB5_BTN_SPEED}, {"FIRE", TAB5_BTN_FIRE},
};

static void draw_buttons(uint16_t *fb)
{
    for (int b = 0; b < 6; b++) {
        int y0 = b * 120;
        uint16_t edge = b == 5 ? 0xF800 : 0x8000;
        for (int x = 1126; x < 1274; x++)
            for (int y = y0 + 6; y < y0 + 114; y++) {
                bool border = y < y0 + 9 || y >= y0 + 111 || x < 1129 || x >= 1271;
                put(fb, x, y, border ? edge : (b == 5 ? 0x2000 : 0x0000));
            }
        const char *s = buttons[b].label;
        text(fb, 1120 + (160 - (int)strlen(s) * 16) / 2, y0 + 52, s, 2, 0xE71C);
    }
}

static void render_left(const hud_t *h)
{
    memset(scratch, 0, SCR_ROWS * LEFT_ROWS * 2);
    stext_centred(10, h->clock, 3, 0xE71C);
    /* mini-map, 2x, with a thin frame; scratch rows are landscape columns */
    const int mx = (160 - 2 * MAP_N) / 2, my = 48;
    for (int x = -2; x < 2 * MAP_N + 2; x++) {
        uint16_t *col = &scratch[(159 - (mx + x)) * LEFT_ROWS + my];
        for (int y = -2; y < 2 * MAP_N + 2; y++) {
            bool frame = x < 0 || y < 0 || x >= 2 * MAP_N || y >= 2 * MAP_N;
            col[y] = frame ? 0x4208 : map_rgb[h->map[(y / 2) * MAP_N + x / 2]];
        }
    }
    if (!h->in_level) stext_centred(my + MAP_N - 4, "NO MAP", 1, 0x8410);
    stext_centred(216, h->battery, 2, 0xE71C);
    stext_centred(240, h->power, 1, 0x8410);
    stext_centred(268, h->sound, 2, h->sound[0] == 'M' ? 0xC800 : 0x07E0);
    stext_centred(298, h->gyro, 1, 0x8410);
}

void tab5_hud_blit(uint16_t *fb)
{
    int i = fb == fbs[0] ? 0 : fb == fbs[1] ? 1 : -1;
    if (i < 0) {
        i = fbs[0] ? 1 : 0;             /* first sight of this buffer: its right band too */
        fbs[i] = fb;
        draw_buttons(fb);
        esp_cache_msync(fb, 720 * 160 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    if (!scratch) {
        scratch = heap_caps_malloc(SCR_ROWS * LEFT_ROWS * 2, MALLOC_CAP_SPIRAM);
        if (!scratch) return;
    }
    int seq = hud_seq;
    if (seq == fb_seq[i]) return;
    if (seq != scratch_seq) {
        int64_t t0 = esp_timer_get_time();
        render_left(&hud[seq & 1]);
        scratch_seq = seq;
        static int64_t log_at;
        if (t0 > log_at) {
            ESP_LOGI(TAG, "left band rendered in %lld us", esp_timer_get_time() - t0);
            log_at = t0 + 5000000;
        }
    }
    fb_seq[i] = seq;
    for (int r = 0; r < SCR_ROWS; r++) {
        memcpy(&fb[(1120 + r) * 720], &scratch[r * LEFT_ROWS], LEFT_ROWS * 2);
    }
    esp_cache_msync(fb + 1120 * 720, 160 * 720 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

int tab5_hud_touch(int lx, int ly)
{
    if (lx >= 1120 && ly >= 0 && ly < 720) return buttons[ly / 120].mask;
    return 0;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
