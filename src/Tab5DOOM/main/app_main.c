// Copyright 2016-2017 Espressif Systems (Shanghai) PTE LTD
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at

//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_partition.h"

#undef false
#undef true
#include "i_system.h"

#include "spi_lcd.h"
#include "tab5_storage.h"
#include "tab5_sound.h"
#include "tab5_wad.h"
#include "tab5_usbpad.h"
#include "tab5_imu.h"
#include "tab5_cam.h"
#include "tab5_hud.h"


extern void jsInit();


void doomEngineTask(void *pvParameters)
{
#ifdef TAB5_SAVE_SELFTEST
    char const *argv[]={"doom", "-cout", "ICWEFDA",
                        "-warp", "1", "1", "-skill", "1", NULL};
    doom_main(8, argv);
#else
    const char **argv;
    tab5_wad_choose();
    int argc = tab5_wad_argv(&argv);
    doom_main(argc, argv);
#endif
}

void app_main()
{
	const esp_partition_t* part;

	part=esp_partition_find_first(66, 6, NULL);
	if (part==0) {
		printf("Couldn't find wad part!\n");
		return;
	}

	tab5_storage_init();
	tab5_cam_clock_init();
	spi_lcd_init();
	tab5_hud_init();
	jsInit();
	tab5_imu_init();
	tab5_sound_hw_init();
	tab5_usbpad_init();
	tab5_cam_init();
	xTaskCreatePinnedToCore(&doomEngineTask, "doomEngine", 22480, NULL, 5, NULL, 0);
}
