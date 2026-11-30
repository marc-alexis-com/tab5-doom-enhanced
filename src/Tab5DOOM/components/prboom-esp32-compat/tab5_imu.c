/*
 * Aiming by turning the tablet: the BMI270's gyroscope used like a mouse.
 *
 * The method is the one GyroWiki (Jibb Smart, "the gyro is a mouse") recommends: the yaw rate,
 * minus a bias measured at rest, times the sensitivity, gives the turn of each tic, 1:1 with the
 * real world at sensitivity 1. Below TIGHTEN_DPS the rate is scaled down rather than cut, which
 * removes the drift of a hand at rest without a dead zone one can feel.
 *
 * The BMI270 is at 0x68 on the system I2C bus; its interrupt line does not reach the ESP32-P4,
 * so it is read once per tic from the engine task (one 6-byte I2C read, ~0.3 ms at 400 kHz).
 *
 * Keys: G toggles gyro aiming, [ and ] change the sensitivity. Both are kept in /save/gyro.cfg.
 */
#include "sdkconfig.h"

#if CONFIG_HW_M5STACK_TAB5

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "bmi270.h"
#include "bsp/m5stack_tab5.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "tab5_imu.h"
#include "tab5_usbpad.h"

static const char *TAG = "tab5_imu";

#define CONFIG_PATH     "/save/gyro.cfg"
#define TIGHTEN_DPS     3.0f    /* below: scaled down, above: 1:1 */
#define REST_DPS        1.5f    /* slower on every axis for REST_US: at rest, bias re-measured */
#define REST_US         1500000
#define UNITS_PER_DEG   (65536.0f / 360.0f)
#define SENS_MIN        1       /* sensitivity in tenths */
#define SENS_MAX        60
#define PAD_DEADZONE    5000
#define PAD_MAX_TURN    1280    /* angleturn units per tic at full right stick, Doom's fast turn */

/*
 * Which sensor axis turns the view, and which way. By default Z, the screen's normal: tilting
 * the tablet left or right like a steering wheel ("aim by tilting"). The vertical axis (Y),
 * turning the whole tablet, was the wrong one (seen on the board, 30/11). H cycles through
 * the six choices, kept in /save/gyro.cfg.
 */
static const struct { int axis; float sign; const char *name; } axes[] = {
    {2, -1.0f, "Z"}, {2, +1.0f, "-Z"}, {1, -1.0f, "Y"}, {1, +1.0f, "-Y"}, {0, -1.0f, "X"}, {0, +1.0f, "-X"},
};
static int axis_mode;
#define YAW_AXIS        (axes[axis_mode].axis)
#define YAW_SIGN        (axes[axis_mode].sign)

static bmi270_handle_t *imu;
static bool enabled = true;
static int sensitivity = 20;    /* tenths: 2.0 */

static float bias[3];
static float rest_sum[3];
static int rest_n;
static int64_t rest_since;
static bool calibrated;
static int64_t last_us;
static float carry;             /* fraction of a unit not turned yet */

/* For the log: peak rate per axis over 5 s */
static float peak[3];
static int64_t log_at;

static void save_config(void)
{
    FILE *f = fopen(CONFIG_PATH, "w");
    if (f) {
        fprintf(f, "%d %d %d\n", enabled, sensitivity, axis_mode);
        fclose(f);
    }
}

static void load_config(void)
{
    FILE *f = fopen(CONFIG_PATH, "r");
    int e, s, a;
    if (f) {
        int n = fscanf(f, "%d %d %d", &e, &s, &a);
        if (n >= 2 && s >= SENS_MIN && s <= SENS_MAX) {
            enabled = e != 0;
            sensitivity = s;
        }
        if (n == 3 && a >= 0 && a < (int)(sizeof(axes) / sizeof(axes[0]))) {
            axis_mode = a;
        }
        fclose(f);
    }
}

void tab5_imu_init(void)
{
    load_config();
    const bmi270_driver_config_t drv = {
        .addr = 0x68,
        .interface = BMI270_USE_I2C,
        .i2c_bus = bsp_i2c_get_handle(),
    };
    esp_err_t err = bmi270_create(&drv, &imu);
    if (err == ESP_OK) {
        const bmi270_config_t cfg = {
            .acce_odr = BMI270_ACC_ODR_100_HZ,
            .acce_range = BMI270_ACC_RANGE_4_G,
            .gyro_odr = BMI270_GYR_ODR_100_HZ,
            .gyro_range = BMI270_GYR_RANGE_1000_DPS,
        };
        err = bmi270_start(imu, &cfg);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "BMI270 not available (%s): no gyro aiming", esp_err_to_name(err));
        imu = NULL;
        return;
    }
    ESP_LOGI(TAG, "BMI270 ready; gyro aiming %s, sensitivity %d.%d", enabled ? "on" : "off",
             sensitivity / 10, sensitivity % 10);
}

static int gyro_turn(void)
{
    float r[3];
    if (!imu || bmi270_get_gyro_data(imu, &r[0], &r[1], &r[2]) != ESP_OK) {
        return 0;
    }
    int64_t now = esp_timer_get_time();
    float dt = last_us ? (now - last_us) / 1e6f : 0;
    last_us = now;
    if (dt > 0.1f) dt = 0.1f;   /* after a pause, a menu or a level load */

    /* Bias: the mean of the raw rates while everything is slow for REST_US. */
    bool still = true;
    for (int i = 0; i < 3; i++) {
        if (fabsf(r[i] - (calibrated ? bias[i] : 0)) > (calibrated ? REST_DPS : 8.0f)) still = false;
    }
    if (still) {
        if (!rest_since) {
            rest_since = now;
            rest_n = 0;
            rest_sum[0] = rest_sum[1] = rest_sum[2] = 0;
        }
        for (int i = 0; i < 3; i++) rest_sum[i] += r[i];
        rest_n++;
        if (now - rest_since >= REST_US && rest_n >= 20) {
            for (int i = 0; i < 3; i++) bias[i] = rest_sum[i] / rest_n;
            if (!calibrated) {
                ESP_LOGI(TAG, "gyro bias %.2f %.2f %.2f deg/s", bias[0], bias[1], bias[2]);
            }
            calibrated = true;
            rest_since = 0;
        }
    } else {
        rest_since = 0;
    }

    for (int i = 0; i < 3; i++) {
        float v = fabsf(r[i] - bias[i]);
        if (v > peak[i]) peak[i] = v;
    }
    if (now >= log_at) {
        if (log_at && (peak[0] > 5 || peak[1] > 5 || peak[2] > 5)) {
            ESP_LOGI(TAG, "peak rate over 5 s: x %.0f y %.0f z %.0f deg/s (yaw = axis %d)", peak[0],
                     peak[1], peak[2], YAW_AXIS);
        }
        peak[0] = peak[1] = peak[2] = 0;
        log_at = now + 5000000;
    }

    if (!enabled || !calibrated) {
        return 0;
    }
    float rate = YAW_SIGN * (r[YAW_AXIS] - bias[YAW_AXIS]);
    float a = fabsf(rate);
    if (a < TIGHTEN_DPS) {
        rate *= a / TIGHTEN_DPS;
    }
    /* Turning the tablet left (counter-clockwise from above) turns the view left: angleturn > 0. */
    float units = rate * dt * UNITS_PER_DEG * sensitivity / 10.0f + carry;
    int turn = (int)units;
    carry = units - turn;
    return turn;
}

static int pad_turn(void)
{
    int x = tab5_usbpad_turn();
    if (abs(x) < PAD_DEADZONE) {
        return 0;
    }
    x += x > 0 ? -PAD_DEADZONE : PAD_DEADZONE;
    /* Right is a negative angleturn. Squared response: fine aim near the centre. */
    long q = (long)x * abs(x) / (32768 - PAD_DEADZONE);
    return (int)(-q * PAD_MAX_TURN / (32768 - PAD_DEADZONE));
}

int tab5_aim_turn(void)
{
    return gyro_turn() + pad_turn();
}

const char *tab5_imu_toggle(void)
{
    static char msg[40];
    if (!imu) {
        return "NO GYRO ON THIS BOARD";
    }
    enabled = !enabled;
    carry = 0;
    save_config();
    snprintf(msg, sizeof(msg), "GYRO AIM %s", enabled ? "ON" : "OFF");
    ESP_LOGI(TAG, "%s", msg);
    return msg;
}

const char *tab5_imu_next_axis(void)
{
    static char msg[40];
    axis_mode = (axis_mode + 1) % (int)(sizeof(axes) / sizeof(axes[0]));
    carry = 0;
    save_config();
    snprintf(msg, sizeof(msg), "GYRO AXIS %s", axes[axis_mode].name);
    ESP_LOGI(TAG, "%s", msg);
    return msg;
}

const char *tab5_imu_sensitivity(int step)
{
    static char msg[40];
    sensitivity += step * 5;
    if (sensitivity < SENS_MIN) sensitivity = SENS_MIN;
    if (sensitivity > SENS_MAX) sensitivity = SENS_MAX;
    save_config();
    snprintf(msg, sizeof(msg), "GYRO SENSITIVITY %d.%d", sensitivity / 10, sensitivity % 10);
    ESP_LOGI(TAG, "%s", msg);
    return msg;
}

/*
 * Face down on a table: the screen's normal points to the floor. The sensor's Z axis is the
 * screen's normal reversed (M5Stack's demo maps the tablet's Z to the sensor's -Z), so at rest
 * face up the sensor reads Z = -1 g, and face down Z = +1 g.
 */
#define FLIP_ON_G       0.75f
#define FLIP_OFF_G      0.30f
#define FLIP_ON_US      500000
#define FLIP_OFF_US     300000

bool tab5_imu_flipped(void)
{
    static bool flipped;
    static int64_t next, since;
    int64_t now = esp_timer_get_time();
    float ax, ay, az;

    if (!imu || now < next) {
        return flipped;
    }
    next = now + 50000;
    if (bmi270_get_acce_data(imu, &ax, &ay, &az) != ESP_OK) {
        return flipped;
    }
    static int logged;
    if (logged < 3 && now > 12000000) {
        ESP_LOGI(TAG, "gravity: x %.2f y %.2f z %.2f g", ax, ay, az);
        logged++;
    }
    bool want = flipped ? az > FLIP_OFF_G : az > FLIP_ON_G;
    if (want == flipped) {
        since = 0;
    } else if (!since) {
        since = now;
    } else if (now - since >= (flipped ? FLIP_OFF_US : FLIP_ON_US)) {
        flipped = want;
        since = 0;
        ESP_LOGI(TAG, "tablet %s (z %.2f g)", flipped ? "face down: pause, mute" : "face up again", az);
    }
    return flipped;
}

const char *tab5_imu_status(void)
{
    static char s[24];
    if (!imu) return "NO GYRO";
    if (!enabled) return "GYRO OFF";
    snprintf(s, sizeof(s), "GYRO %d.%d %s", sensitivity / 10, sensitivity % 10, axes[axis_mode].name);
    return s;
}

#endif /* CONFIG_HW_M5STACK_TAB5 */
