/*
 * USB gamepad on the Tab5's USB-A port (the ESP32-P4's high-speed OTG controller, in host mode).
 *
 * Any HID gamepad or joystick whose report descriptor declares Generic Desktop axes, a hat
 * switch and buttons: the descriptor is parsed once (lx_hid_parse.c, from the ESP32-P4
 * Launcher), each input report is decoded into axes and buttons, and those become the same
 * TAB5_BTN_* mask as the keyboard and the touchscreen. Xbox pads (XInput, vendor class 0xFF)
 * are not HID and are not supported.
 *
 * The BSP switches the port's 5 V on at boot (IO expander PI4IOE5V6408 at 0x44, pin P3,
 * USB5V_EN). Three small tasks on core 0: the USB host library, the HID driver, and ours,
 * which opens devices as they arrive. All their stacks are in internal RAM: they start from
 * app_main, before the engine takes it.
 */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "usb/hid_host.h"
#include "usb/usb_host.h"

#include "gamepad.h"
#include "lx_hid_parse.h"
#include "tab5_usbpad.h"

static const char *TAG = "tab5_usbpad";

#define STACK           3072
#define AXIS_THRESHOLD  16384       /* half way: a direction counts as pressed */

static QueueHandle_t connect_q;
static hid_host_device_handle_t pad;    /* one pad at a time */
static hid_layout_t layout;
static bool has_layout;
static hid_state_t state;
static volatile int pad_mask;
static volatile int16_t pad_turn;       /* right stick X, -32768..32767 */

/* Buttons by their HID number, as most generic pads number them (1 = south face button). */
static const struct {
    uint8_t button;
    int mask;
} button_map[] = {
    {1, TAB5_BTN_FIRE},
    {2, TAB5_BTN_USE},
    {3, TAB5_BTN_WEAPON},
    {4, TAB5_BTN_SPEED},
    {5, TAB5_BTN_STRAFE},       /* L1 */
    {6, TAB5_BTN_SPEED},        /* R1 */
    {7, TAB5_BTN_FIRE},         /* L2, as a button */
    {8, TAB5_BTN_FIRE},         /* R2, as a button */
    {9, TAB5_BTN_MAP},          /* select / back */
    {10, TAB5_BTN_ESCAPE},      /* start */
};

static int state_to_mask(const hid_state_t *s)
{
    int mask = 0;
    int x = s->axis[HID_AX_X];
    int y = s->axis[HID_AX_Y];

    if (x < -AXIS_THRESHOLD) mask |= TAB5_BTN_LEFT;
    if (x > AXIS_THRESHOLD) mask |= TAB5_BTN_RIGHT;
    if (y < -AXIS_THRESHOLD) mask |= TAB5_BTN_UP;
    if (y > AXIS_THRESHOLD) mask |= TAB5_BTN_DOWN;

    /* hat: 0..7 clockwise from up, -1 centred */
    static const int hat_mask[8] = {
        TAB5_BTN_UP, TAB5_BTN_UP | TAB5_BTN_RIGHT, TAB5_BTN_RIGHT, TAB5_BTN_RIGHT | TAB5_BTN_DOWN,
        TAB5_BTN_DOWN, TAB5_BTN_DOWN | TAB5_BTN_LEFT, TAB5_BTN_LEFT, TAB5_BTN_LEFT | TAB5_BTN_UP,
    };
    if (s->hat[0] >= 0 && s->hat[0] < 8) {
        mask |= hat_mask[s->hat[0]];
    }
    for (size_t i = 0; i < sizeof(button_map) / sizeof(button_map[0]); i++) {
        if (s->buttons & (1u << (button_map[i].button - 1))) {
            mask |= button_map[i].mask;
        }
    }
    return mask;
}

static void interface_cb(hid_host_device_handle_t h, const hid_host_interface_event_t ev, void *arg)
{
    switch (ev) {
    case HID_HOST_INTERFACE_EVENT_INPUT_REPORT: {
        uint8_t data[64];
        size_t len = 0;
        if (h != pad || !has_layout ||
            hid_host_device_get_raw_input_report_data(h, data, sizeof(data), &len) != ESP_OK || !len) {
            break;
        }
        if (hid_layout_decode(&layout, data, len, &state)) {
            int mask = state_to_mask(&state);
            if (mask != pad_mask) {
                ESP_LOGD(TAG, "mask 0x%03x", mask);
            }
            pad_mask = mask;
            /* Right stick: Z or Rx for X depending on the pad */
            pad_turn = hid_has(&layout, HID_AX_Z) ? state.axis[HID_AX_Z] : state.axis[HID_AX_RX];
        }
        break;
    }
    case HID_HOST_INTERFACE_EVENT_DISCONNECTED:
        ESP_LOGI(TAG, "pad unplugged");
        if (h == pad) {
            pad = NULL;
            pad_mask = 0;
            pad_turn = 0;
        }
        hid_host_device_close(h);
        break;
    case HID_HOST_INTERFACE_EVENT_TRANSFER_ERROR:
        ESP_LOGW(TAG, "transfer error");
        break;
    default:
        break;
    }
}

static void driver_cb(hid_host_device_handle_t h, const hid_host_driver_event_t ev, void *arg)
{
    if (ev == HID_HOST_DRIVER_EVENT_CONNECTED) {
        xQueueSend(connect_q, &h, 0);
    }
}

static void open_device(hid_host_device_handle_t h)
{
    hid_host_dev_params_t params;
    if (hid_host_device_get_params(h, &params) != ESP_OK) {
        return;
    }
    const hid_host_device_config_t cfg = {.callback = interface_cb};
    if (hid_host_device_open(h, &cfg) != ESP_OK) {
        ESP_LOGW(TAG, "open failed");
        return;
    }
    hid_host_dev_info_t info = {0};
    hid_host_get_device_info(h, &info);

    bool usable = false;
    if (params.proto == HID_PROTOCOL_NONE && pad == NULL) {
        size_t dlen = 0;
        const uint8_t *desc = hid_host_get_report_descriptor(h, &dlen);
        hid_layout_t l;
        if (desc && hid_layout_parse(desc, dlen, &l)) {
            int axes = 0;
            for (int a = 0; a < HID_AX_COUNT; a++) axes += hid_has(&l, a);
            ESP_LOGI(TAG, "%04X:%04X gamepad: %d axes, %d buttons, %d hats", info.VID, info.PID, axes,
                     l.buttons, l.hats);
            layout = l;
            hid_state_init(&state);
            has_layout = true;
            usable = true;
        }
    }
    if (!usable) {
        ESP_LOGI(TAG, "%04X:%04X interface protocol %d: not a gamepad, ignored", info.VID, info.PID,
                 params.proto);
        hid_host_device_close(h);
        return;
    }
    /* Some pads (DualShock 4) pull VBUS down while configuring: let it settle. */
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_err_t err = ESP_FAIL;
    for (int attempt = 0; attempt < 3 && err != ESP_OK; attempt++) {
        err = hid_host_device_start(h);
        if (err != ESP_OK) vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "start failed: %s", esp_err_to_name(err));
        hid_host_device_close(h);
        return;
    }
    pad = h;
}

static void pad_task(void *arg)
{
    for (;;) {
        hid_host_device_handle_t h;
        if (xQueueReceive(connect_q, &h, portMAX_DELAY)) {
            open_device(h);
        }
    }
}

static void usb_lib_task(void *arg)
{
    for (;;) {
        uint32_t flags;
        usb_host_lib_handle_events(portMAX_DELAY, &flags);
        if (flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
            usb_host_device_free_all();
        }
    }
}

void tab5_usbpad_init(void)
{
    const usb_host_config_t host_cfg = {.intr_flags = ESP_INTR_FLAG_LEVEL1};
    esp_err_t err = usb_host_install(&host_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "USB host install failed: %s", esp_err_to_name(err));
        return;
    }
    connect_q = xQueueCreate(4, sizeof(hid_host_device_handle_t));
    if (!connect_q ||
        xTaskCreatePinnedToCore(usb_lib_task, "usb_lib", STACK, NULL, 8, NULL, 0) != pdPASS ||
        xTaskCreatePinnedToCore(pad_task, "usb_pad", STACK, NULL, 5, NULL, 0) != pdPASS) {
        ESP_LOGE(TAG, "no memory for the USB tasks");
        return;
    }
    const hid_host_driver_config_t hid_cfg = {
        .create_background_task = true,
        .task_priority = 5,
        .stack_size = STACK,
        .core_id = 0,
        .callback = driver_cb,
    };
    err = hid_host_install(&hid_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HID host install failed: %s", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "USB host ready on the USB-A port");
}

int tab5_usbpad_mask(void)
{
    return pad_mask;
}

int tab5_usbpad_turn(void)
{
    return pad_turn;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
