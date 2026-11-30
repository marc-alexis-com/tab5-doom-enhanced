#pragma once

/* Gyro aiming with the Tab5's BMI270. Call tab5_imu_init() once the save partition is mounted. */
void tab5_imu_init(void);

/* Turn for this tic, in Doom angleturn units (positive = left): the gyroscope plus the right
 * stick of a USB pad. Read once per tic, from the engine task. */
int tab5_aim_turn(void);

/* Settings, from the keyboard; each returns the message to show. */
const char *tab5_imu_toggle(void);
const char *tab5_imu_sensitivity(int step);
/* The next of the six axis and direction choices (H). */
const char *tab5_imu_next_axis(void);

#include <stdbool.h>
/* Whether the tablet lies face down (for half a second). Polled once per tic. */
bool tab5_imu_flipped(void);
/* "GYRO 2.0", "GYRO OFF" or "NO GYRO", for the band beside the game. */
const char *tab5_imu_status(void);
