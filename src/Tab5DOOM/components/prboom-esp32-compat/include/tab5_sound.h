#ifndef TAB5_SOUND_H
#define TAB5_SOUND_H

/* Starts the codec and the sound task. Call it once from app_main, after the display
 * (which sets up the I2C bus and the I/O expanders) and before the engine. */
void tab5_sound_hw_init(void);

/* Speaker level one step up (+1) or down (-1), 0 (muted, the boot level) to 10. Returns the
 * message to show. */
const char *tab5_sound_volume_step(int step);

#include <stdbool.h>
/* The speaker level, 0 (muted) to 10. */
int tab5_sound_level(void);
/* Silence the speaker without changing its level (tablet face down). */
void tab5_sound_hold(bool silent);

#endif
