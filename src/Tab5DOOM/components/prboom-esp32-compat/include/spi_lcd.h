#include "sdkconfig.h"
#include <stdbool.h>
#include <stdint.h>

bool spi_lcd_frame_due(void);
void spi_lcd_wait_finish();
void spi_lcd_send(const uint8_t *scr);
void spi_lcd_init();

#if CONFIG_HW_M5STACK_TAB5
#include "esp_lcd_touch.h"
/* The touchscreen created with the panel, or NULL. Native portrait coordinates, 720 x 1280. */
esp_lcd_touch_handle_t spi_lcd_touch(void);
#endif
