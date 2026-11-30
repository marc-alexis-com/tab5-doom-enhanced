#pragma once

/* USB gamepad on the Tab5's USB-A port. Call tab5_usbpad_init() from app_main, before the engine. */
void tab5_usbpad_init(void);

/* Buttons held on the pad, as TAB5_BTN_* bits (gamepad.h); 0 without a pad. */
int tab5_usbpad_mask(void);

/* Right stick X, -32768 (left) .. 32767 (right); 0 without a pad. */
int tab5_usbpad_turn(void);
