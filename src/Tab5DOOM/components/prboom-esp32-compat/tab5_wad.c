/*
 * WAD selection on the Tab5.
 *
 * At boot the microSD card is mounted, /sdcard/doom/ is listed and every *.wad in it is
 * identified from its header and directory. When the card holds any, a menu drawn into Doom's
 * own 320x240 frame lets the player pick an IWAD and tick PWADs (mods). The chosen files are
 * read whole into PSRAM, and the card is unmounted before the game starts: the game never
 * touches the card again, and nothing is ever written to it (files opened read-only, no
 * format on mount failure). Without a card, or without WADs on it, the flash WAD starts at
 * once, as before.
 *
 * Reading: each file goes into one 64-byte aligned, DMA-capable PSRAM buffer, read in 64 KiB
 * chunks with read(2). Aligned buffers let the SDMMC driver transfer straight into them;
 * unaligned ones fall back to one sector at a time, about 8 times slower (measured by the
 * ESP32-P4 Launcher project, 11.5 against 1.5 MB/s).
 */
#define _GNU_SOURCE     /* strcasestr */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "bsp/m5stack_tab5.h"
#include "esp_partition.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "font8x8_basic.h"
#include "gamepad.h"
#include "spi_lcd.h"
#include "tab5_wad.h"

static const char *TAG = "tab5_wad";

#define MOUNT_POINT     "/sdcard"
#define WAD_DIR         MOUNT_POINT "/doom"
#define MAX_ENTRIES     32
#define CHUNK           (64 * 1024)
#define AUTOSTART_S     20
#define FLASH_IWAD      "DOOM1.WAD"

extern const uint8_t prboom_support_start[] asm("_binary_prboom_support_wad_start");
extern const uint8_t prboom_support_end[] asm("_binary_prboom_support_wad_end");
extern uint16_t lcdpal[256];

typedef struct {
    char name[64];          /* file name, as PrBoom will open it */
    char label[28];
    size_t size;
    bool iwad;
    bool on_card;           /* false: the flash WAD */
    bool ticked;            /* PWADs only */
} entry_t;

static entry_t entries[MAX_ENTRIES];
static int n_entries;

typedef struct {
    char name[64];
    uint8_t *data;
    size_t size;
} loaded_t;

static loaded_t loaded[MAX_ENTRIES];
static int n_loaded;

static char iwad_name[64] = FLASH_IWAD;
static bool iwad_from_card;
static const char *argv_buf[4 + MAX_ENTRIES];
static int argc_buf;

/* ---------------------------------------------------------------- identification */

static bool has_wad_suffix(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && strcasecmp(name + n - 4, ".wad") == 0;
}

static bool lump_is(const char lump[8], const char *name)
{
    return strncmp(lump, name, 8) == 0;
}

/* Reads the header and the directory; fills iwad and label. False when not a WAD. */
static bool identify(const char *path, entry_t *e)
{
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        return false;
    }
    struct {
        char id[4];
        int32_t numlumps;
        int32_t infotableofs;
    } header;
    bool ok = read(fd, &header, sizeof(header)) == sizeof(header) &&
              (!memcmp(header.id, "IWAD", 4) || !memcmp(header.id, "PWAD", 4)) &&
              header.numlumps >= 0 && header.numlumps < 65536 && header.infotableofs >= 12;
    if (!ok) {
        close(fd);
        return false;
    }
    e->iwad = !memcmp(header.id, "IWAD", 4);

    int e1 = 0, e2 = 0, e4 = 0, maps = 0;
    bool freedoom = false, freedm = false;
    if (e->iwad && lseek(fd, header.infotableofs, SEEK_SET) == header.infotableofs) {
        struct {
            int32_t pos, size;
            char name[8];
        } lump[64];
        int left = header.numlumps;
        while (left > 0) {
            int want = left < 64 ? left : 64;
            if (read(fd, lump, want * sizeof(lump[0])) != (ssize_t)(want * sizeof(lump[0]))) {
                break;
            }
            for (int i = 0; i < want; i++) {
                const char *n = lump[i].name;
                if (n[0] == 'E' && n[2] == 'M' && n[4] == 0) {
                    if (n[1] == '1') e1++;
                    else if (n[1] == '2' || n[1] == '3') e2++;
                    else if (n[1] == '4') e4++;
                } else if (n[0] == 'M' && n[1] == 'A' && n[2] == 'P' && n[5] == 0) {
                    maps++;
                } else if (lump_is(n, "FREEDOOM")) {
                    freedoom = true;
                } else if (lump_is(n, "FREEDM")) {
                    freedm = true;
                }
            }
            left -= want;
        }
    }
    close(fd);

    /* PrBoom tells TNT and Plutonia from Doom II by file name only (d_main.c, IdentifyVersion). */
    const char *label;
    if (!e->iwad) {
        label = e->name;
    } else if (strcasestr(e->name, "tnt")) {
        label = "Final Doom: TNT";
    } else if (strcasestr(e->name, "plutonia")) {
        label = "Final Doom: Plutonia";
    } else if (freedm) {
        label = "FreeDM";
    } else if (freedoom && maps) {
        label = "Freedoom: Phase 2";
    } else if (freedoom) {
        label = "Freedoom: Phase 1";
    } else if (maps >= 30) {
        label = "Doom II";
    } else if (e4 >= 9) {
        label = "The Ultimate Doom";
    } else if (e2 >= 18) {
        label = "Doom (registered)";
    } else if (e1 >= 9) {
        label = "Doom (shareware)";
    } else {
        label = "Unknown IWAD";
    }
    snprintf(e->label, sizeof(e->label), "%s", label);
    return true;
}

static int entry_order(const void *a, const void *b)
{
    const entry_t *x = a, *y = b;
    if (x->iwad != y->iwad) return x->iwad ? -1 : 1;
    return strcasecmp(x->name, y->name);
}

static void scan_card(void)
{
    DIR *dir = opendir(WAD_DIR);
    if (!dir) {
        ESP_LOGI(TAG, "no %s directory on the card", WAD_DIR);
        return;
    }
    struct dirent *d;
    while ((d = readdir(dir)) != NULL && n_entries < MAX_ENTRIES) {
        if (!has_wad_suffix(d->d_name) || strlen(d->d_name) >= sizeof(entries[0].name)) {
            continue;
        }
        char path[sizeof(WAD_DIR) + 1 + sizeof(entries[0].name)];
        strlcpy(path, WAD_DIR "/", sizeof(path));
        strlcat(path, d->d_name, sizeof(path));
        struct stat st;
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            continue;
        }
        entry_t *e = &entries[n_entries];
        memset(e, 0, sizeof(*e));
        strlcpy(e->name, d->d_name, sizeof(e->name));
        e->size = st.st_size;
        e->on_card = true;
        if (!identify(path, e)) {
            ESP_LOGW(TAG, "%s: not a WAD, skipped", d->d_name);
            continue;
        }
        ESP_LOGI(TAG, "%s: %s, %u bytes, %s", e->name, e->iwad ? "IWAD" : "PWAD",
                 (unsigned)e->size, e->label);
        n_entries++;
    }
    closedir(dir);
    qsort(entries, n_entries, sizeof(entries[0]), entry_order);
}

/* ---------------------------------------------------------------- drawing */

enum { C_BLACK, C_TEXT, C_RED, C_BAR, C_DIM, C_GREEN };

static uint8_t *screen;

static void set_palette(void)
{
    static const uint16_t colours[] = {
        [C_BLACK] = 0x0000,
        [C_TEXT]  = 0xE71C,     /* light grey */
        [C_RED]   = 0xC000,     /* Doom title red */
        [C_BAR]   = 0x4208,     /* selection bar */
        [C_DIM]   = 0x8410,
        [C_GREEN] = 0x37E6,
    };
    memset(lcdpal, 0, sizeof(lcdpal));
    memcpy(lcdpal, colours, sizeof(colours));
}

static void fill(int x, int y, int w, int h, uint8_t c)
{
    for (int j = y; j < y + h && j < 240; j++) {
        memset(screen + j * 320 + x, c, (x + w > 320 ? 320 - x : w));
    }
}

static void text(int x, int y, const char *s, uint8_t c, int scale)
{
    for (; *s && x + 8 * scale <= 320; s++, x += 8 * scale) {
        const unsigned char *g = font8x8_basic[(unsigned char)*s & 0x7f];
        for (int row = 0; row < 8 * scale; row++) {
            for (int col = 0; col < 8 * scale; col++) {
                if (g[row / scale] & (1 << (col / scale))) {
                    screen[(y + row) * 320 + x + col] = c;
                }
            }
        }
    }
}

static void text_centred(int y, const char *s, uint8_t c, int scale)
{
    text((320 - (int)strlen(s) * 8 * scale) / 2, y, s, c, scale);
}

/* ---------------------------------------------------------------- menu */

#define LIST_Y      40
#define ROW_H       13
#define ROWS        12

static void draw_menu(int selected, int top, int countdown)
{
    memset(screen, C_BLACK, 320 * 240);
    text_centred(8, "CHOOSE A GAME", C_RED, 2);
    for (int r = 0; r < ROWS && top + r < n_entries; r++) {
        const entry_t *e = &entries[top + r];
        int y = LIST_Y + r * ROW_H;
        if (top + r == selected) {
            fill(4, y - 2, 312, ROW_H - 1, C_BAR);
        }
        char line[41];
        if (e->iwad) {
            snprintf(line, sizeof(line), "%-22.22s %13.13s", e->label, e->name);
            text(8, y, line, C_TEXT, 1);
        } else {
            snprintf(line, sizeof(line), "[%c] mod: %.28s", e->ticked ? 'x' : ' ', e->name);
            text(8, y, line, e->ticked ? C_GREEN : C_DIM, 1);
        }
    }
    text_centred(206, "W/S move  ENTER play  SPACE tick mod", C_DIM, 1);
    if (countdown > 0) {
        char line[48];
        snprintf(line, sizeof(line), "tap a line twice  -  starts in %2d s", countdown);
        text_centred(222, line, C_DIM, 1);
    } else {
        text_centred(222, "tap a line, tap it again to play", C_DIM, 1);
    }
    spi_lcd_send(screen);
}

/* Returns the index of the IWAD to start. */
static int run_menu(void)
{
    int selected = 0;
    for (int i = 0; i < n_entries; i++) {
        if (entries[i].iwad && entries[i].on_card) {
            selected = i;
            break;
        }
    }
    int top = 0;
    int old_keys = gamepadKeyboardMask();
    bool was_touched = true;        /* a finger already down at boot is not a tap */
    int64_t deadline = esp_timer_get_time() + AUTOSTART_S * 1000000LL;
    bool touched_ever = false;

    for (;;) {
        int countdown = 0;
        if (!touched_ever) {
            int64_t left = deadline - esp_timer_get_time();
            if (left <= 0) {
                ESP_LOGI(TAG, "no input for %d s: starting %s", AUTOSTART_S, entries[selected].name);
                return selected;
            }
            countdown = (int)((left + 999999) / 1000000);
        }
        if (selected < top) top = selected;
        if (selected >= top + ROWS) top = selected - ROWS + 1;
        draw_menu(selected, top, countdown);

        int activate = -1;
        int keys = gamepadKeyboardMask();
        int pressed = keys & ~old_keys;
        old_keys = keys;
        if (pressed) touched_ever = true;
        if (pressed & TAB5_BTN_UP) {
            selected = (selected + n_entries - 1) % n_entries;
        }
        if (pressed & TAB5_BTN_DOWN) {
            selected = (selected + 1) % n_entries;
        }
        if (pressed & (TAB5_BTN_FIRE | TAB5_BTN_USE)) {
            activate = selected;
        }

        int tx, ty;
        bool touched = gamepadTouchDoom(&tx, &ty);
        if (touched && !was_touched) {
            touched_ever = true;
            int row = (ty - LIST_Y + 2) / ROW_H;
            if (ty >= LIST_Y - 2 && row < ROWS && top + row < n_entries) {
                if (top + row == selected) {
                    activate = selected;
                } else {
                    selected = top + row;
                }
            }
        }
        was_touched = touched;

        if (activate >= 0) {
            entry_t *e = &entries[activate];
            if (e->iwad) {
                return activate;
            }
            e->ticked = !e->ticked;
        }
        vTaskDelay(pdMS_TO_TICKS(30));
    }
}

/* ---------------------------------------------------------------- loading */

static void draw_loading(const char *name, size_t done, size_t total)
{
    memset(screen, C_BLACK, 320 * 240);
    char line[41];
    snprintf(line, sizeof(line), "loading %.32s", name);
    text_centred(100, line, C_TEXT, 1);
    fill(40, 120, 240, 10, C_BAR);
    if (total) {
        fill(40, 120, (int)((uint64_t)240 * done / total), 10, C_RED);
    }
    spi_lcd_send(screen);
}

static void draw_message(const char *a, const char *b)
{
    memset(screen, C_BLACK, 320 * 240);
    text_centred(100, a, C_RED, 1);
    text_centred(116, b, C_TEXT, 1);
    spi_lcd_send(screen);
}

static bool load(const entry_t *e)
{
    char path[sizeof(WAD_DIR) + 1 + sizeof(e->name)];
    snprintf(path, sizeof(path), "%s/%s", WAD_DIR, e->name);

    size_t alloc = (e->size + 63) & ~(size_t)63;
    uint8_t *buf = heap_caps_aligned_alloc(64, alloc, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!buf) {
        ESP_LOGE(TAG, "%s: no %u bytes of PSRAM (largest free block %u)", e->name, (unsigned)alloc,
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        return false;
    }
    int fd = open(path, O_RDONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "%s: cannot open", path);
        free(buf);
        return false;
    }
    int64_t t0 = esp_timer_get_time();
    size_t done = 0;
    while (done < e->size) {
        size_t want = e->size - done < CHUNK ? e->size - done : CHUNK;
        ssize_t got = read(fd, buf + done, want);
        if (got <= 0) {
            break;
        }
        done += got;
        if ((done & (1024 * 1024 - 1)) < CHUNK || done == e->size) {
            draw_loading(e->name, done, e->size);
        }
    }
    close(fd);
    int64_t us = esp_timer_get_time() - t0;
    if (done != e->size) {
        ESP_LOGE(TAG, "%s: read %u of %u bytes", e->name, (unsigned)done, (unsigned)e->size);
        free(buf);
        return false;
    }
    ESP_LOGI(TAG, "%s: %u bytes in %lld ms, %u KB/s", e->name, (unsigned)done, us / 1000,
             (unsigned)(us ? (uint64_t)done * 1000000 / us / 1024 : 0));

    loaded_t *l = &loaded[n_loaded++];
    snprintf(l->name, sizeof(l->name), "%s", e->name);
    l->data = buf;
    l->size = done;
    return true;
}

static void forget_loaded(void)
{
    for (int i = 0; i < n_loaded; i++) {
        free(loaded[i].data);
    }
    n_loaded = 0;
}

#ifdef TAB5_WAD_SELFTEST
/* Developer check of the in-memory path without a card: the flash WAD is copied to PSRAM and
 * started as if it came from the card, with the built-in prboom.wad added. */
static void selftest_from_flash(void)
{
    const esp_partition_t *part = esp_partition_find_first(66, 6, NULL);
    uint8_t *buf = part ? heap_caps_aligned_alloc(64, part->size, MALLOC_CAP_SPIRAM) : NULL;
    if (!buf || esp_partition_read(part, 0, buf, part->size) != ESP_OK) {
        ESP_LOGE(TAG, "selftest: cannot copy the flash WAD");
        free(buf);
        return;
    }
    loaded_t *l = &loaded[n_loaded++];
    strlcpy(l->name, "doom1.wad", sizeof(l->name));
    l->data = buf;
    l->size = part->size;
    strlcpy(iwad_name, l->name, sizeof(iwad_name));
    iwad_from_card = true;
    ESP_LOGW(TAG, "selftest: flash WAD served from PSRAM as %s, with prboom.wad", iwad_name);
}
#endif

/* ---------------------------------------------------------------- public */

void tab5_wad_choose(void)
{
    argv_buf[0] = "doom";
    argv_buf[1] = "-cout";
    argv_buf[2] = "ICWEFDA";
    argc_buf = 3;

    int64_t t0 = esp_timer_get_time();
    esp_err_t err = bsp_sdcard_init(MOUNT_POINT, 4);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "no card (%s, %lld ms): flash WAD", esp_err_to_name(err),
                 (esp_timer_get_time() - t0) / 1000);
        return;
    }
    ESP_LOGI(TAG, "card mounted in %lld ms; files are only read", (esp_timer_get_time() - t0) / 1000);
    scan_card();

    int iwads = 0;
    for (int i = 0; i < n_entries; i++) {
        iwads += entries[i].iwad;
    }
    if (n_entries == 0) {
        ESP_LOGI(TAG, "no WAD in %s: flash WAD", WAD_DIR);
        bsp_sdcard_deinit(MOUNT_POINT);
#ifdef TAB5_WAD_SELFTEST
        selftest_from_flash();
        argv_buf[argc_buf] = NULL;
#endif
        return;
    }

    /* The flash WAD is always offered, last of the IWADs. */
    if (n_entries < MAX_ENTRIES) {
        memmove(&entries[iwads + 1], &entries[iwads], (n_entries - iwads) * sizeof(entries[0]));
        entry_t *f = &entries[iwads];
        memset(f, 0, sizeof(*f));
        snprintf(f->name, sizeof(f->name), FLASH_IWAD);
        snprintf(f->label, sizeof(f->label), "Doom shareware (flash)");
        f->iwad = true;
        n_entries++;
    }

    screen = heap_caps_malloc(320 * 240, MALLOC_CAP_SPIRAM);
    if (!screen) {
        ESP_LOGE(TAG, "no memory for the menu: flash WAD");
        bsp_sdcard_deinit(MOUNT_POINT);
        return;
    }
    set_palette();
    int chosen = run_menu();
    const entry_t *iwad = &entries[chosen];
    ESP_LOGI(TAG, "chosen: %s (%s)", iwad->name, iwad->label);

    bool ok = !iwad->on_card || load(iwad);
    for (int i = 0; ok && i < n_entries; i++) {
        if (!entries[i].iwad && entries[i].ticked) {
            ok = load(&entries[i]);
        }
    }
    bsp_sdcard_deinit(MOUNT_POINT);
    ESP_LOGI(TAG, "card unmounted; PSRAM free %u, largest block %u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));

    if (!ok) {
        draw_message("could not load the WAD", "starting the flash shareware");
        vTaskDelay(pdMS_TO_TICKS(3000));
        forget_loaded();
    } else {
        if (iwad->on_card) {
            snprintf(iwad_name, sizeof(iwad_name), "%s", iwad->name);
            iwad_from_card = true;
        }
        int pwads = 0;
        for (int i = 0; i < n_loaded; i++) {
            if (strcmp(loaded[i].name, iwad_name) != 0) {
                if (pwads++ == 0) {
                    argv_buf[argc_buf++] = "-file";
                }
                argv_buf[argc_buf++] = loaded[i].name;
            }
        }
    }
    argv_buf[argc_buf] = NULL;
    free(screen);
    screen = NULL;
}

const char *tab5_wad_iwad(void)
{
    return iwad_name;
}

bool tab5_wad_needs_support(void)
{
    return iwad_from_card;
}

int tab5_wad_argv(const char ***argv)
{
    if (argc_buf == 0) {
        argv_buf[0] = "doom";
        argv_buf[1] = "-cout";
        argv_buf[2] = "ICWEFDA";
        argv_buf[3] = NULL;
        argc_buf = 3;
    }
    *argv = argv_buf;
    return argc_buf;
}

bool tab5_wad_lookup(const char *name, const uint8_t **data, size_t *size)
{
    if (strcasecmp(name, "prboom.wad") == 0) {
        *data = prboom_support_start;
        *size = prboom_support_end - prboom_support_start;
        return true;
    }
    for (int i = 0; i < n_loaded; i++) {
        if (strcasecmp(name, loaded[i].name) == 0) {
            *data = loaded[i].data;
            *size = loaded[i].size;
            return true;
        }
    }
    return false;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
