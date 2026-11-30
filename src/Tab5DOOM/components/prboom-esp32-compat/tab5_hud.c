/*
 * The bands beside the game (tablet in landscape, 160 pixels on each side of the 960x720 image),
 * the help screen and the death selfie.
 *
 * Their look comes from the WAD (tab5_hud_theme.c, built once by the engine): a dark floor flat,
 * bevelled panels, Doom's message font and the status bar's red digits.
 *
 * Engine side (core 0, tab5_hud_frame): every 30 ms, a 152x160 mini-map around the player in
 * the automap's colours (red walls, brown floor steps, yellow ceiling steps, white arrow),
 * turning so that the player faces up (monsters as dots were tried: confetti all over); every second, the RX8130 clock
 * and the INA226 battery monitor. The result goes into one of two hud_t.
 *
 * Display side (core 1, tab5_hud_blit): each DPI frame buffer keeps what its map shows and only
 * the pixels that changed are written (writing all of them cost 3 to 8 ms: this PSRAM is shared
 * with the camera, the scan-out and the PPA). Text is redrawn only when it changes, buttons only
 * when pressed or released.
 *
 * At start-up: battery charging on (the BSP leaves it off; M5Stack's demo turns it on), the
 * INA226 averaging 16 samples, and the RX8130 set to the build time if it was never set.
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
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "font8x8_basic.h"
#include "gamepad.h"
#include "tab5_cam.h"
#include "tab5_hud.h"
#include "tab5_hud_theme.h"
#include "tab5_imu.h"
#include "tab5_sound.h"

static const char *TAG = "tab5_hud";

#define MAP_SCALE   4           /* map units per mini-map pixel, as a shift: 16 */
#define TOP_Y1      MAP_FRAME_Y /* clock: landscape rows 0..55 */
#define STATS_Y0    228         /* battery, volume, gyro: rows 228..599 */
#define STATS_Y1    600

/* The automap's palette indices (am_map.c) */
enum { M_BG = 0, M_WALL = 176, M_FLOOR = 64, M_CEIL = 231, M_PLAYER = 209 };

typedef struct {
    uint8_t *map;               /* MAP_W x MAP_H palette indices, column-major (a column is a
                                 * panel row), PSRAM */
    char clock[8];
    char battery[12];
    char power[16];
    char sound[12];
    char gyro[16];
    bool in_level;
} hud_t;

static hud_t hud[2];
static volatile int hud_seq;            /* hud[hud_seq & 1] is the current one */
static volatile bool theme_ok;
static i2c_master_dev_handle_t rtc, ina;
static volatile bool help_shown;

/* ------------------------------------------------------------------ clock, battery */

static int bcd(uint8_t v)
{
    return (v >> 4) * 10 + (v & 15);
}

static uint8_t to_bcd(int v)
{
    return (v / 10) << 4 | v % 10;
}

static bool rtc_read(uint8_t t[7])
{
    uint8_t reg = 0x10;
    if (!rtc || i2c_master_transmit_receive(rtc, &reg, 1, t, 7, 20) != ESP_OK) return false;
    bool bcd_ok = (t[0] & 0x0f) < 10 && (t[1] & 0x0f) < 10 && (t[2] & 0x0f) < 10 &&
                  (t[6] & 0x0f) < 10 && (t[6] >> 4) < 10;
    return bcd_ok && bcd(t[2] & 0x3f) < 24 && bcd(t[1] & 0x7f) < 60 && bcd(t[6]) >= 25;
}

static void read_clock(hud_t *h)
{
    uint8_t t[7];
    if (rtc_read(t)) {
        snprintf(h->clock, sizeof(h->clock), "%02d:%02d", bcd(t[2] & 0x3f), bcd(t[1] & 0x7f));
    } else {
        strcpy(h->clock, "--:--");
    }
}

/* Never set (it counts from a power-up with an invalid year): set it to the build time, the
 * local time of the computer that built the firmware, a few minutes early at most. */
static void set_clock_if_unset(void)
{
#ifdef TAB5_BUILD_TIME
    uint8_t t[7];
    if (!rtc || rtc_read(t)) return;
    unsigned long long b = TAB5_BUILD_TIME;     /* YYYYMMDDhhmmss */
    int Y = b / 10000000000ULL % 100, M = b / 100000000 % 100, D = b / 1000000 % 100;
    int h = b / 10000 % 100, m = b / 100 % 100, s = b % 100;
    uint8_t reg = 0x1e, ctrl = 0;
    i2c_master_transmit_receive(rtc, &reg, 1, &ctrl, 1, 20);
    uint8_t stop[2] = {0x1e, ctrl | 0x40};                          /* STOP while writing */
    uint8_t date[8] = {0x10, to_bcd(s), to_bcd(m), to_bcd(h), 1, to_bcd(D), to_bcd(M), to_bcd(Y)};
    uint8_t run[2] = {0x1e, ctrl & ~0x40};
    uint8_t flags[2] = {0x1d, 0};                                   /* clear VLF and the others */
    bool ok = i2c_master_transmit(rtc, stop, 2, 20) == ESP_OK &&
              i2c_master_transmit(rtc, date, 8, 20) == ESP_OK &&
              i2c_master_transmit(rtc, run, 2, 20) == ESP_OK &&
              i2c_master_transmit(rtc, flags, 2, 20) == ESP_OK;
    ESP_LOGI(TAG, "RX8130 was never set: set to the build time 20%02d-%02d-%02d %02d:%02d:%02d (%s)",
             Y, M, D, h, m, s, ok ? "ok" : "failed");
#endif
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

/* ------------------------------------------------------------------ mini-map */

static void plot(uint8_t *m, int x, int y, uint8_t c)
{
    if ((unsigned)x < MAP_W && (unsigned)y < MAP_H) m[x * MAP_H + y] = c;
}

/* Liang-Barsky against the rectangle, then Bresenham, 2 pixels thick */
static void line(uint8_t *m, int x0, int y0, int x1, int y1, uint8_t c)
{
    float t0 = 0, t1 = 1, dx = x1 - x0, dy = y1 - y0;
    const float p[4] = {-dx, dx, -dy, dy};
    const float q[4] = {x0, MAP_W - 1 - x0, y0, MAP_H - 1 - y0};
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
    bool steep = -ey > ex;
    for (;;) {
        plot(m, ax, ay, c);
        if (steep) plot(m, ax + 1, ay, c); else plot(m, ax, ay + 1, c);
        if (ax == bx && ay == by) break;
        int e2 = 2 * err;
        if (e2 >= ey) { err += ey; ax += sx; }
        if (e2 <= ex) { err += ex; ay += sy; }
    }
}

/* map coordinates -> mini-map pixel, player at the centre facing up */
static void to_map(int x, int y, int px, int py, int s, int c, int *mx, int *my)
{
    long dx = x - px, dy = y - py;
    long rx = (dx * s - dy * c) >> FRACBITS;
    long fy = (dx * c + dy * s) >> FRACBITS;
    *mx = MAP_W / 2 + (int)(rx >> MAP_SCALE);
    *my = MAP_H / 2 - (int)(fy >> MAP_SCALE);
}

static void build_map(hud_t *h)
{
    uint8_t *m = h->map;
    memset(m, M_BG, MAP_W * MAP_H);
    player_t *p = &players[consoleplayer];
    h->in_level = gamestate == GS_LEVEL && p->mo;
    if (!h->in_level) {
        return;
    }
    int px = p->mo->x >> FRACBITS, py = p->mo->y >> FRACBITS;
    int fa = p->mo->angle >> ANGLETOFINESHIFT;
    int s = finesine[fa], c = finecosine[fa];   /* FRACUNIT = 1.0 */
    int range = (MAP_H << MAP_SCALE) * 3 / 4;   /* farther than any corner */
    bool all = p->powers[pw_allmap] != 0;

    for (int i = 0; i < numlines; i++) {
        const line_t *l = &lines[i];
        if (l->flags & ML_DONTDRAW) continue;
        if (!(l->flags & ML_MAPPED) && !all) continue;
        uint8_t col;
        if (!l->backsector || (l->flags & ML_SECRET)) col = M_WALL;
        else if (l->backsector->floorheight != l->frontsector->floorheight) col = M_FLOOR;
        else if (l->backsector->ceilingheight != l->frontsector->ceilingheight) col = M_CEIL;
        else continue;                          /* like the automap: nothing to see */
        int x[2] = {l->v1->x >> FRACBITS, l->v2->x >> FRACBITS};
        int y[2] = {l->v1->y >> FRACBITS, l->v2->y >> FRACBITS};
        if ((x[0] < px - range && x[1] < px - range) || (x[0] > px + range && x[1] > px + range) ||
            (y[0] < py - range && y[1] < py - range) || (y[0] > py + range && y[1] > py + range)) {
            continue;
        }
        int ax, ay, bx, by;
        to_map(x[0], y[0], px, py, s, c, &ax, &ay);
        to_map(x[1], y[1], px, py, s, c, &bx, &by);
        line(m, ax, ay, bx, by, col);
    }
    /* the player: the automap's arrow, pointing up */
    static const signed char arrow[][4] = {
        {0, -9, 0, 9}, {0, -9, -5, -4}, {0, -9, 5, -4}, {-4, 7, 0, 3}, {4, 7, 0, 3},
    };
    for (unsigned k = 0; k < sizeof(arrow) / sizeof(arrow[0]); k++)
        line(m, MAP_W / 2 + arrow[k][0], MAP_H / 2 + arrow[k][1], MAP_W / 2 + arrow[k][2],
             MAP_H / 2 + arrow[k][3], M_PLAYER);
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
    help_shown = t >= 40 && t < 70;         /* and the help screen after it */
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

/* ------------------------------------------------------------------ the help screen */

/* Every control, over the view (palette indices: 4 white, 176 red, 231 yellow, 0 black). */
static void draw_help(uint8_t *screen)
{
    static const char *const lines[] = {
        "#KEYBOARD",
        "E A S D, arrows  move, turn",
        "Ctrl, F, Enter   fire",
        "Space            open, use",
        "Aa (Shift)       run",
        "Alt + A / D      strafe",
        "1 - 9, 0         weapons",
        "Tab   map        Esc   menu",
        "P     pause      + -   volume",
        "G gyro on/off  [ ] sensitivity",
        "H gyro axis    K this help",
        "#TOUCH (landscape)",
        "top strip  ESC MAP PAUSE WPN",
        "left half  move, turn",
        "right half run, strafe, use",
        "right band MENU MAP GUN OPEN RUN FIRE",
        "#TABLET",
        "tilt         aim (gyro)",
        "face down    pause, silence",
        "#USB PAD",
        "stick, hat   move   1 fire  2 use",
        "3 weapon  4/R1 run  L1 strafe",
        "select map  start menu",
    };
    const int n = sizeof(lines) / sizeof(lines[0]);
    /* above row 200: the status bar is not redrawn every frame, it would keep the box */
    const int x0 = 12, y0 = 2, w = 296, hgt = n * 8 + 6;
    for (int y = y0; y < y0 + hgt && y < 240; y++)
        for (int x = x0; x < x0 + w; x++)
            screen[y * 320 + x] = (x == x0 || x == x0 + w - 1 || y == y0 || y == y0 + hgt - 1) ? 176 : 0;
    for (int i = 0; i < n; i++) {
        const char *s = lines[i];
        uint8_t col = 4;
        if (*s == '#') { s++; col = 176; }
        int x = x0 + 6, y = y0 + 3 + i * 8;
        for (; *s && x + 8 <= x0 + w; s++, x += 8) {
            const unsigned char *g = font8x8_basic[(unsigned char)*s & 0x7f];
            for (int r = 0; r < 8; r++)
                for (int k = 0; k < 8; k++)
                    if (g[r] & (1 << k)) screen[(y + r) * 320 + x + k] = col;
        }
    }
}

/* ------------------------------------------------------------------ engine side */

void tab5_hud_frame(uint8_t *screen)
{
    static int64_t next_map, next_slow;
    static bool theme_tried;
    int64_t now = esp_timer_get_time();

    if (!theme_tried) {
        theme_tried = true;
        theme_ok = theme_build();       /* the WAD is loaded by the first frame */
    }
    death_selfie(screen);
    if (help_shown) draw_help(screen);
    if (now < next_map || !hud[0].map || !hud[1].map) return;
    next_map = now + 30000;

    int seq = hud_seq;
    hud_t *h = &hud[(seq + 1) & 1];
    const hud_t *cur = &hud[seq & 1];
    memcpy(h->clock, cur->clock, sizeof(h->clock));
    memcpy(h->battery, cur->battery, sizeof(h->battery));
    memcpy(h->power, cur->power, sizeof(h->power));
    build_map(h);
    if (now >= next_slow) {
        next_slow = now + 1000000;
        read_clock(h);
        read_battery(h);
    }
    int lvl = tab5_sound_level();
    if (lvl) snprintf(h->sound, sizeof(h->sound), "%d", lvl);
    else strcpy(h->sound, "MUTED");
    snprintf(h->gyro, sizeof(h->gyro), "%s", tab5_imu_status());
    hud_seq = seq + 1;
}

void tab5_hud_init(void)
{
    for (int i = 0; i < 2; i++) {
        hud[i].map = heap_caps_calloc(1, MAP_W * MAP_H, MALLOC_CAP_SPIRAM);
    }
    i2c_master_bus_handle_t bus = bsp_i2c_get_handle();
    const i2c_device_config_t rtc_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x32, .scl_speed_hz = 400000};
    const i2c_device_config_t ina_cfg = {.dev_addr_length = I2C_ADDR_BIT_LEN_7, .device_address = 0x41, .scl_speed_hz = 400000};
    if (i2c_master_bus_add_device(bus, &rtc_cfg, &rtc) != ESP_OK) rtc = NULL;
    if (i2c_master_bus_add_device(bus, &ina_cfg, &ina) != ESP_OK) ina = NULL;

    /* Charging on, as M5Stack's demo does (the BSP's start-up leaves CHG_EN low). */
    bsp_set_charge_qc_en(true);
    bsp_set_charge_en(true);
    /* INA226: average 16 samples, 1.1 ms conversions, shunt and bus continuous (0x4527) */
    if (ina) {
        uint8_t cfg[3] = {0x00, 0x45, 0x27};
        i2c_master_transmit(ina, cfg, 3, 20);
    }
    set_clock_if_unset();

    read_clock(&hud[0]);
    read_battery(&hud[0]);
    strcpy(hud[0].sound, "MUTED");
    ESP_LOGI(TAG, "clock %s, %s %s, charging on", hud[0].clock, hud[0].battery, hud[0].power);
}

/* ------------------------------------------------------------------ display side */

#define LEFT(fb) ((fb) + 1120 * 720)    /* the left band: panel rows 1120..1279 */

static const int button_mask[6] = {
    TAB5_BTN_ESCAPE, TAB5_BTN_MAP, TAB5_BTN_WEAPON, TAB5_BTN_USE, TAB5_BTN_SPEED, TAB5_BTN_FIRE,
};

static uint16_t *fbs[2];
static int fb_seq[2] = {-1, -1};        /* the hud_t each frame buffer shows */
static char fb_text[2][96];             /* its text */
static int fb_pressed[2];               /* its lit buttons */
static uint8_t *fb_map[2];              /* its map, as palette indices */
static volatile int pressed_mask;

void tab5_hud_pressed(int mask)
{
    pressed_mask = mask;
}

void tab5_hud_toggle_help(void)
{
    help_shown = !help_shown;
}

/* Landscape rows y0..y1 of the left band back to the theme's background */
static void restore_left(uint16_t *fb, int y0, int y1)
{
    for (int r = 0; r < 160; r++)
        memcpy(&LEFT(fb)[r * 720 + y0], &theme_left[r * 720 + y0], (y1 - y0) * 2);
}

static void draw_text(uint16_t *fb, const hud_t *h)
{
    uint16_t *band = LEFT(fb);
    restore_left(fb, 0, TOP_Y1);
    restore_left(fb, STATS_Y0, STATS_Y1);
    theme_number(band, 1120, 0, 10, h->clock, 2);
    theme_text_centred(band, 1120, 0, 236, "BATTERY", 2, -1);
    if (strncmp(h->battery, "BAT ", 4) == 0) theme_number(band, 1120, 0, 258, h->battery + 4, 2);
    else theme_text_centred(band, 1120, 0, 266, h->battery, 2, -1);
    theme_text_centred(band, 1120, 0, 298, h->power, 2, -1);
    theme_text_centred(band, 1120, 0, 340, "VOLUME", 2, -1);
    if (h->sound[0] >= '0' && h->sound[0] <= '9') theme_number(band, 1120, 0, 362, h->sound, 2);
    else theme_text_centred(band, 1120, 0, 370, h->sound, 2, -1);
    theme_text_centred(band, 1120, 0, 420, h->gyro, 2, -1);
}

static void draw_map(uint16_t *fb, int i, const hud_t *h)
{
    uint8_t *shown = fb_map[i];
    const uint8_t *m = h->map;
    for (int x = 0; x < MAP_W; x++) {
        uint16_t *row = &fb[tab5_hud_index(MAP_X + x, MAP_Y)];   /* one panel row */
        const uint8_t *col = &m[x * MAP_H];
        uint8_t *was = &shown[x * MAP_H];
        for (int y = 0; y < MAP_H; y++) {
            if (col[y] != was[y]) {
                row[y] = theme_pal[col[y]];
                was[y] = col[y];
            }
        }
    }
}

void tab5_hud_blit(uint16_t *fb)
{
    if (!theme_ok) return;
    int i = fb == fbs[0] ? 0 : fb == fbs[1] ? 1 : -1;
    if (i < 0) {
        /* first sight of this buffer: both bands from the theme */
        i = fbs[0] ? 1 : 0;
        fbs[i] = fb;
        fb_map[i] = heap_caps_malloc(MAP_W * MAP_H, MALLOC_CAP_SPIRAM);
        if (!fb_map[i]) return;
        memset(fb_map[i], 0xff, MAP_W * MAP_H);     /* nothing drawn yet: all differ */
        memcpy(fb, theme_right[0], 160 * 720 * 2);
        memcpy(LEFT(fb), theme_left, 160 * 720 * 2);
        fb_pressed[i] = 0;
        fb_text[i][0] = 0;
        esp_cache_msync(fb, 160 * 720 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
        esp_cache_msync(LEFT(fb), 160 * 720 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }
    if (!fb_map[i]) return;

    int pressed = pressed_mask;
    if (pressed != fb_pressed[i]) {
        for (int b = 0; b < 6; b++) {
            bool down = pressed & button_mask[b], was = fb_pressed[i] & button_mask[b];
            if (down == was) continue;
            /* the button's landscape rows b*120..b*120+119, from the up or down image */
            for (int r = 0; r < 160; r++)
                memcpy(&fb[r * 720 + b * 120], &theme_right[down][r * 720 + b * 120], 120 * 2);
        }
        fb_pressed[i] = pressed;
        esp_cache_msync(fb, 160 * 720 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
    }

    int seq = hud_seq;
    if (seq == fb_seq[i] || !hud[0].map || !hud[1].map) return;
    fb_seq[i] = seq;
    const hud_t *h = &hud[seq & 1];
    draw_map(fb, i, h);
    char now[96];
    snprintf(now, sizeof(now), "%s|%s|%s|%s|%s", h->clock, h->battery, h->power, h->sound, h->gyro);
    if (strcmp(now, fb_text[i]) != 0) {
        strcpy(fb_text[i], now);
        draw_text(fb, h);
    }
    esp_cache_msync(LEFT(fb), 160 * 720 * 2, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_UNALIGNED);
}

int tab5_hud_touch(int lx, int ly)
{
    if (lx >= 1120 && ly >= 0 && ly < 720) return button_mask[ly / 120];
    if (lx < 160 && ly >= HELP_Y && ly < HELP_Y + 108) return TAB5_BTN_HELP;
    return 0;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
