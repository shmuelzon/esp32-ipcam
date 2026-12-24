#ifndef CAMERA_H
#define CAMERA_H

#include <limits.h>
#include <stddef.h>
#include <stdint.h>

/* Named sensor settings, see camera_setting_set() */
#define CAMERA_SETTING_UNSET INT_MIN       /* Leave the sensor's default */
#define CAMERA_SETTING_AUTO (INT_MIN + 1)  /* For exposure/gain: automatic */

typedef int (*camera_setting_get_cb_t)(const char *name);

void camera_start(void);
void camera_stop(void);
uint32_t camera_capture_failures_get(int reset);
/* Change a single setting at runtime, e.g. "exposure" (CAMERA_SETTING_AUTO or
 * line periods), "gain" (AUTO or 0..30), "gain_ceiling" (2..128x),
 * "exposure_limit" (max auto exposure in line periods, OV3660), "ae_level",
 * "night_mode", "sharpness", "denoise", "brightness", "contrast",
 * "saturation", "wb_mode" (0 auto, 1 sunny, 2 cloudy, 3 office, 4 home), "awb",
 * "awb_gain", "lenc", "raw_gma", "bpc", "wpc", "dcw", "quality".
 * Returns 0 on success, -1 if unknown or not supported by the sensor */
int camera_setting_set(const char *name, int value);
/* Apply every setting for which get() returns a value (not UNSET), after
 * camera_initialize() */
void camera_settings_apply(camera_setting_get_cb_t get);
/* Raw sensor register access (advanced tuning). Address format is sensor
 * specific, e.g. OV3660: 16-bit addresses, OV2640: bank (0x100 = sensor) | reg.
 * Returns the (masked) value read, or -1 on error */
int camera_reg_get(int reg, int mask);
int camera_reg_set(int reg, int mask, int value);
/* Current sensor settings and readouts as a JSON object */
int camera_settings_json(char *buf, size_t len);
/* Detected sensor, e.g. "OV2640" */
const char *camera_sensor_name_get(void);
/* Current exposure (line periods) and gain (x) as chosen by the sensor */
int camera_sensor_status_get(int *exposure, float *gain);


int camera_initialize(int pwdn, int reset, int xclk, int siod, int sioc, int d7,
    int d6, int d5, int d4, int d3, int d2, int d1, int d0, int vsync, int href,
    int pclk, const char *resolution, int fps, uint8_t vflip, uint8_t hmirror,
    int quality);

#endif
