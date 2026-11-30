#ifndef GAMEPAD_H
#define GAMEPAD_H

void gamepadInit(void);
void gamepadPoll(void);

#include "sdkconfig.h"
#if CONFIG_HW_M5STACK_TAB5
#include <stdbool.h>

enum {
	TAB5_BTN_UP          = 1 << 0,
	TAB5_BTN_DOWN        = 1 << 1,
	TAB5_BTN_LEFT        = 1 << 2,
	TAB5_BTN_RIGHT       = 1 << 3,
	TAB5_BTN_FIRE        = 1 << 4,
	TAB5_BTN_USE         = 1 << 5,
	TAB5_BTN_STRAFE      = 1 << 6,
	TAB5_BTN_SPEED       = 1 << 7,
	TAB5_BTN_MAP         = 1 << 8,
	TAB5_BTN_ESCAPE      = 1 << 9,
	TAB5_BTN_PAUSE       = 1 << 10,
	TAB5_BTN_WEAPON      = 1 << 11,
	/* Settings, handled in gamepadPoll(), never sent to the game as keys */
	TAB5_BTN_GYRO        = 1 << 12,     /* G: gyro aiming on/off */
	TAB5_BTN_SENS_DOWN   = 1 << 13,     /* [ */
	TAB5_BTN_SENS_UP     = 1 << 14,     /* ] */
	TAB5_BTN_VOL_DOWN    = 1 << 15,     /* - */
	TAB5_BTN_VOL_UP      = 1 << 16,     /* + (the = key) */
	TAB5_BTN_GYRO_AXIS   = 1 << 17,     /* H: next gyro axis */
	TAB5_BTN_HELP        = 1 << 18,     /* K, or the ? KEYS button: every control on screen */
};

/* Keys held on the Tab5 Keyboard and the USB pad, as TAB5_BTN_* bits. Same task as gamepadPoll() only. */
int gamepadKeyboardMask(void);
/* Where the screen is touched, in Doom's 320x240 frame; false when untouched or outside it. */
bool gamepadTouchDoom(int *x, int *y);
#endif


#endif