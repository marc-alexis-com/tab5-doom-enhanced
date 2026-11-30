#pragma once

/* The front camera's picture in place of Doomguy's face. */

#define FACE_W 35       /* the whole face recess of the status bar, x 143..177 */
#define FACE_H 37       /* rows 203..239 of the 240-row screen */

/* The sensor's 24 MHz clock. From app_main, before spi_lcd_init(). */
void tab5_cam_clock_init(void);

/* Start the sensor and the capture task. From app_main, before the engine. */
void tab5_cam_init(void);

/* Doom's PLAYPAL (768 bytes): the camera picture is mapped to its colours. */
void tab5_cam_set_palette(const unsigned char *playpal);

#define SELFIE_W 160
#define SELFIE_H 120

/* Take one SELFIE_W x SELFIE_H picture from the next frame (the death selfie). */
void tab5_cam_request_selfie(void);
/* That picture in Doom's palette once taken, else NULL. */
const unsigned char *tab5_cam_selfie(void);

/* The latest face, FACE_W x FACE_H palette indices, or NULL before the first one. */
const unsigned char *tab5_cam_face(void);
