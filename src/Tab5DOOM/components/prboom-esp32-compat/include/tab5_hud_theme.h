#pragma once

/* The side bands' look, made from the WAD (tab5_hud_theme.c); shared with tab5_hud.c. */

#include <stdbool.h>
#include <stdint.h>

/* Layout of the left band, landscape rows */
#define MAP_X        4          /* the map, landscape columns 4..155 */
#define MAP_W        152
#define MAP_FRAME_Y  56
#define MAP_Y        60         /* the map, landscape rows 60..219 */
#define MAP_H        160
#define HELP_Y       606        /* the ? KEYS button, rows 606..713 */

typedef struct {
    uint8_t w, h;
    uint8_t *px;                /* w x h palette indices, 0xff transparent */
} glyph_t;

extern uint16_t theme_pal[256];
extern glyph_t theme_small[64];
extern glyph_t theme_big[12];
extern uint16_t *theme_left;        /* panel rows 1120..1279 */
extern uint16_t *theme_right[2];    /* panel rows 0..159: buttons up, down */

/* Engine side, once the WAD is loaded. */
bool theme_build(void);

/* Drawing into panel-layout images whose first row is panel row `base` (the frame buffer: 0).
 * tint: -1 for the glyph's own colours, else an RGB565 colour. */
void theme_glyph(uint16_t *dst, int base, int lx, int ly, const glyph_t *g, int scale, int tint);
int theme_text_width(const char *s, int scale);
void theme_text(uint16_t *dst, int base, int lx, int ly, const char *s, int scale, int tint);
void theme_text_centred(uint16_t *dst, int base, int band_x, int ly, const char *s, int scale, int tint);
int theme_big_width(const char *s, int scale);
void theme_number(uint16_t *dst, int base, int band_x, int ly, const char *s, int scale);
void theme_panel(uint16_t *dst, int base, int x0, int y0, int w, int h, int fill, bool sunk);
