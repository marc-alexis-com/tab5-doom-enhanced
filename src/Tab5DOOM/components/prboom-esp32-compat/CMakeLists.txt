idf_component_register(
    SRCS
        "gamepad.c"
        "i_main.c"
        "i_network.c"
        "i_sound.c"
        "i_system.c"
        "i_video.c"
        "psxcontroller.c"
        "spi_lcd.c"
        "tab5_storage.c"
        "tab5_usbpad.c"
        "tab5_imu.c"
        "tab5_cam.c"
        "tab5_hud.c"
        "tab5_hud_theme.c"
        "tab5_wad.c"
        "lx_hid_parse.c"
    INCLUDE_DIRS "include"
    EMBED_FILES "prboom-support.wad"
    REQUIRES prboom esp_driver_gpio esp_driver_i2c esp_driver_spi freertos spi_flash esp_partition
    PRIV_REQUIRES esp_psram spiffs
)

if(CONFIG_HW_M5STACK_TAB5)
    idf_component_optional_requires(PUBLIC m5stack_tab5)
    idf_component_optional_requires(PRIVATE esp_driver_ppa esp_timer esp_mm esp_lcd espressif__usb espressif__usb_host_hid espressif__bmi270 espressif__esp_video espressif__esp_cam_sensor)
endif()

# Silent build: everything is mixed and metered in the log, but only zeros reach the codec.
option(TAB5_SOUND_MUTE "Mix sound and music but send silence to the speaker" OFF)
if(TAB5_SOUND_MUTE)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TAB5_SOUND_MUTE=1)
endif()

# Build time (YYYYMMDDhhmmss, local time of the building computer): sets the RX8130 if it was
# never set. outils/build.sh passes it.
if(TAB5_BUILD_TIME)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TAB5_BUILD_TIME=${TAB5_BUILD_TIME}ULL)
endif()

# Test build: screenshots on the console, and a faked death (the selfie) at 13-40 s.
option(TAB5_SCREENSHOT "Dump the frame buffer every 15 s and fake a death at 13-40 s" OFF)
if(TAB5_SCREENSHOT)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TAB5_SCREENSHOT=1)
endif()

# Developer check: serve the flash WAD from PSRAM as if it came from the SD card.
option(TAB5_WAD_SELFTEST "Load the flash WAD into PSRAM and start it through the card path" OFF)
if(TAB5_WAD_SELFTEST)
    target_compile_definitions(${COMPONENT_LIB} PRIVATE TAB5_WAD_SELFTEST=1)
endif()

# Explicit developer-only hardware regression. Never included in normal builds.
option(TAB5_SAVE_SELFTEST "Run destructive slot-8 save/reboot/load regression" OFF)
if(TAB5_SAVE_SELFTEST)
    target_sources(${COMPONENT_LIB} PRIVATE "../../tests/save_selftest.c")
    target_compile_definitions(${COMPONENT_LIB} PUBLIC TAB5_SAVE_SELFTEST=1)
endif()

target_compile_options(${COMPONENT_LIB} PRIVATE
    -Wno-error=char-subscripts
    -Wno-error=unused-value
    -Wno-error=parentheses
    -Wno-error=int-to-pointer-cast
    -Wno-pointer-sign
    -Wno-error=unused-but-set-parameter
    -Wno-error=maybe-uninitialized
)
