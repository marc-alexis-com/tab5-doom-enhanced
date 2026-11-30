#pragma once

#include <stdbool.h>
#include <stdint.h>

/*
 * The two 160-pixel bands left and right of the game, tablet in landscape:
 *   left:  clock (RX8130), mini-map turning with the player, battery (INA226), volume and gyro;
 *   right: six touch buttons, ESC MAP WPN USE RUN FIRE, top to bottom.
 */

/* I2C devices. From app_main, after spi_lcd_init() (which starts the bus). */
void tab5_hud_init(void);

/* Engine side, once per frame from I_FinishUpdate(): refreshes the band's data at 10 Hz and
 * draws the death selfie over the 8-bit frame when there is one to show. */
void tab5_hud_frame(uint8_t *screen);

/* Display side, from the display task, before each flip: brings the bands of that frame buffer
 * (portrait 720x1280 RGB565) up to date and writes them back from the cache. */
void tab5_hud_blit(uint16_t *fb);

/* The buttons held (TAB5_BTN_* mask), lit in the right band. Once per tic, from gamepadPoll(). */
void tab5_hud_pressed(int mask);

/* Show or hide the list of every control, over the game (K, or the ? KEYS button). */
void tab5_hud_toggle_help(void);

/* The touch button under a landscape point (1280x720), as a TAB5_BTN_* mask; 0 elsewhere. */
int tab5_hud_touch(int lx, int ly);

/* Landscape point (1280x720) <-> portrait panel pixel, the same mapping as the touch layout. */
static inline int tab5_hud_index(int lx, int ly)
{
    return (1279 - lx) * 720 + ly;
}
