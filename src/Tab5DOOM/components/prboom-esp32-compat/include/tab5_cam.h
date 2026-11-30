#pragma once

/* The front camera's picture in place of Doomguy's face. */

#define FACE_W 24       /* the face patch's width */
#define FACE_H 36       /* its 29 rows, stretched by 6/5 on the 240-row screen */

/* The sensor's 24 MHz clock. From app_main, before spi_lcd_init(). */
void tab5_cam_clock_init(void);

/* Start the sensor and the capture task. From app_main, before the engine. */
void tab5_cam_init(void);

/* Doom's PLAYPAL (768 bytes): the camera picture is mapped to its colours. */
void tab5_cam_set_palette(const unsigned char *playpal);

/* The latest face, FACE_W x FACE_H palette indices, or NULL before the first one. */
const unsigned char *tab5_cam_face(void);
