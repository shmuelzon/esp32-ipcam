#include "camera.h"
#include "rtp.h"
#include <esp_camera.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "Camera";

int camera_sensor_status_get(int *exposure, float *gain);

static uint8_t is_capturing = 0;
static SemaphoreHandle_t capture_semaphore;
static uint32_t capture_failures = 0;

static void camera_release_fb(void *fb)
{
    esp_camera_fb_return((camera_fb_t *)fb);
}

static void camera_capture_task(void *pvParameter)
{
    const TickType_t period = pdMS_TO_TICKS(1000 / (int)pvParameter);
    TickType_t last_wake = xTaskGetTickCount();
    camera_fb_t *fb;

    while (1)
    {
        if (xSemaphoreTake(capture_semaphore, portMAX_DELAY) != pdTRUE)
            continue;

        if (!(fb = esp_camera_fb_get()))
        {
            ESP_LOGE(TAG, "Camera capture failed");
            capture_failures++;
            xSemaphoreGive(capture_semaphore);
            continue;
        }

        /* XXX TODO Should go through ipcam.c */
        rtp_send_jpeg(fb->width, fb->height, fb->buf, fb->len,
            esp_timer_get_time(), camera_release_fb, fb);

        xSemaphoreGive(capture_semaphore);

        /* Keep a steady frame rate. If we fell behind, e.g. after being
         * stopped, don't try to catch up */
        if (xTaskGetTickCount() - last_wake >= period)
            last_wake = xTaskGetTickCount();
        else
            xTaskDelayUntil(&last_wake, period);
    };

    vTaskDelete(NULL);
}

static int set_gainceiling_x(sensor_t *s, int x)
{
    int i;

    /* The OV3660/OV5640 driver writes its argument as is to the gain ceiling
     * register, which is in 1/16 units (the default 0xf8 is 15.5x) */
    if (s->id.PID == OV3660_PID || s->id.PID == OV5640_PID)
    {
        if (x < 1 || x > 64)
            return -1;
        return s->set_gainceiling(s, (gainceiling_t)(x * 16 > 0x3ff ? 0x3ff : x * 16));
    }

    /* 2x, 4x, ... 128x => GAINCEILING_2X ... GAINCEILING_128X */
    for (i = GAINCEILING_2X; i <= GAINCEILING_128X; i++)
    {
        if (x == (2 << i))
            return s->set_gainceiling(s, (gainceiling_t)i);
    }

    return -1;
}

static int gainceiling_x_get(sensor_t *s)
{
    if (s->id.PID == OV3660_PID || s->id.PID == OV5640_PID)
        return (s->get_reg(s, 0x3a18, 0x03) << 8 | s->get_reg(s, 0x3a19, 0xff)) / 16;

    return 2 << s->status.gainceiling;
}

/* OV3660/OV5640: auto exposure works in steps of the mains (anti-flicker)
 * period and is limited to a number of them, by default ~50ms, after which it
 * only adds gain (noisier, and on the OV3660 a green tint in dark areas). Set
 * the limit in line periods, up to the frame length */
#define OV3660_B50_STEP 0x3a08 /* 16-bit, lines per 50Hz band */
#define OV3660_B60_STEP 0x3a0a /* 16-bit, lines per 60Hz band */
#define OV3660_B50_MAX 0x3a0e
#define OV3660_B60_MAX 0x3a0d

static int set_exposure_limit(sensor_t *s, int lines)
{
    int step50, step60, vts;

    if (s->id.PID != OV3660_PID && s->id.PID != OV5640_PID)
        return -1;

    vts = s->get_reg(s, 0x380e, 0xffff);
    step50 = s->get_reg(s, OV3660_B50_STEP, 0xffff);
    step60 = s->get_reg(s, OV3660_B60_STEP, 0xffff);
    if (vts <= 0 || step50 <= 0 || step60 <= 0)
        return -1;
    if (lines <= 0 || lines > vts)
        lines = vts;

    return s->set_reg(s, OV3660_B50_MAX, 0xff, lines / step50 ? lines / step50 : 1)
        || s->set_reg(s, OV3660_B60_MAX, 0xff, lines / step60 ? lines / step60 : 1);
}

static int exposure_limit_get(sensor_t *s)
{
    if (s->id.PID != OV3660_PID && s->id.PID != OV5640_PID)
        return -1;

    return s->get_reg(s, OV3660_B50_MAX, 0xff) *
        s->get_reg(s, OV3660_B50_STEP, 0xffff);
}

static int set_exposure(sensor_t *s, int value)
{
    if (value == CAMERA_SETTING_AUTO)
        return s->set_exposure_ctrl(s, 1);
    if (s->set_exposure_ctrl(s, 0) < 0)
        return -1;
    return s->set_aec_value(s, value);
}

static int set_gain(sensor_t *s, int value)
{
    if (value == CAMERA_SETTING_AUTO)
        return s->set_gain_ctrl(s, 1);
    if (s->set_gain_ctrl(s, 0) < 0)
        return -1;
    return s->set_agc_gain(s, value);
}

#define SENSOR_SETTER(field) \
    static int set_##field(sensor_t *s, int v) \
    { return s->set_##field ? s->set_##field(s, v) : -1; }
SENSOR_SETTER(ae_level)
SENSOR_SETTER(aec2)
SENSOR_SETTER(sharpness)
SENSOR_SETTER(denoise)
SENSOR_SETTER(brightness)
SENSOR_SETTER(contrast)
SENSOR_SETTER(saturation)
SENSOR_SETTER(wb_mode)
SENSOR_SETTER(whitebal)
SENSOR_SETTER(awb_gain)
SENSOR_SETTER(lenc)
SENSOR_SETTER(raw_gma)
SENSOR_SETTER(bpc)
SENSOR_SETTER(wpc)
SENSOR_SETTER(dcw)
SENSOR_SETTER(quality)

static const struct {
    const char *name;
    int (*set)(sensor_t *s, int value);
} settings[] = {
    { "exposure", set_exposure },
    { "gain", set_gain },
    { "gain_ceiling", set_gainceiling_x },
    { "exposure_limit", set_exposure_limit },
    { "ae_level", set_ae_level },
    { "night_mode", set_aec2 },
    { "sharpness", set_sharpness },
    { "denoise", set_denoise },
    { "brightness", set_brightness },
    { "contrast", set_contrast },
    { "saturation", set_saturation },
    { "wb_mode", set_wb_mode },
    { "awb", set_whitebal },
    { "awb_gain", set_awb_gain },
    { "lenc", set_lenc },
    { "raw_gma", set_raw_gma },
    { "bpc", set_bpc },
    { "wpc", set_wpc },
    { "dcw", set_dcw },
    { "quality", set_quality },
};

int camera_setting_set(const char *name, int value)
{
    sensor_t *s = esp_camera_sensor_get();
    size_t i;

    if (!s)
        return -1;

    for (i = 0; i < sizeof(settings) / sizeof(settings[0]); i++)
    {
        if (strcmp(settings[i].name, name))
            continue;

        if (settings[i].set(s, value) < 0)
        {
            ESP_LOGW(TAG, "Setting %s=%d is not supported by this sensor",
                name, value);
            return -1;
        }
        ESP_LOGI(TAG, "Set %s=%d", name, value);
        return 0;
    }

    ESP_LOGW(TAG, "Unknown camera setting %s", name);
    return -1;
}

void camera_settings_apply(camera_setting_get_cb_t get)
{
    size_t i;
    int value;

    for (i = 0; i < sizeof(settings) / sizeof(settings[0]); i++)
    {
        /* Quality is a regular (required) setting, applied at init */
        if (!strcmp(settings[i].name, "quality"))
            continue;
        if ((value = get(settings[i].name)) != CAMERA_SETTING_UNSET)
            camera_setting_set(settings[i].name, value);
    }
}

int camera_reg_get(int reg, int mask)
{
    sensor_t *s = esp_camera_sensor_get();

    return s && s->get_reg ? s->get_reg(s, reg, mask) : -1;
}

int camera_reg_set(int reg, int mask, int value)
{
    sensor_t *s = esp_camera_sensor_get();

    if (!s || !s->set_reg)
        return -1;

    ESP_LOGI(TAG, "Set register 0x%04x (mask 0x%02x) = 0x%02x", reg, mask, value);
    return s->set_reg(s, reg, mask, value);
}

int camera_settings_json(char *buf, size_t len)
{
    sensor_t *s = esp_camera_sensor_get();
    camera_status_t *st;
    int exposure = -1;
    float gain = -1;

    if (!s)
        return -1;

    int exposure_max = 1200; /* OV2640 */

    st = &s->status;
    camera_sensor_status_get(&exposure, &gain);
    /* OV3660/OV5640: exposure is limited by the frame length (VTS) */
    if (s->id.PID == OV3660_PID || s->id.PID == OV5640_PID)
        exposure_max = s->get_reg(s, 0x380e, 0xffff);
    return snprintf(buf, len,
        "{\"sensor\":\"%s\",\"exposure_now\":%d,\"gain_now\":%.2f,"
        "\"exposure_max\":%d,"
        "\"aec\":%u,\"aec_value\":%d,\"ae_level\":%d,\"aec2\":%u,"
        "\"agc\":%u,\"agc_gain\":%u,\"gain_ceiling\":%d,"
        "\"exposure_limit\":%d,\"quality\":%u,"
        "\"brightness\":%d,\"contrast\":%d,\"saturation\":%d,"
        "\"sharpness\":%d,\"denoise\":%u,\"awb\":%u,\"awb_gain\":%u,"
        "\"wb_mode\":%u,\"lenc\":%u,\"raw_gma\":%u,\"bpc\":%u,\"wpc\":%u,"
        "\"dcw\":%u}",
        camera_sensor_name_get(), exposure, gain, exposure_max, st->aec,
        st->aec_value,
        st->ae_level, st->aec2, st->agc, st->agc_gain, gainceiling_x_get(s),
        exposure_limit_get(s),
        st->quality, st->brightness, st->contrast, st->saturation,
        st->sharpness, st->denoise, st->awb, st->awb_gain, st->wb_mode,
        st->lenc, st->raw_gma, st->bpc, st->wpc, st->dcw);
}

const char *camera_sensor_name_get(void)
{
    sensor_t *s = esp_camera_sensor_get();
    camera_sensor_info_t *info = s ? esp_camera_sensor_get_info(&s->id) : NULL;

    return info ? info->name : "unknown";
}

int camera_sensor_status_get(int *exposure, float *gain)
{
    sensor_t *s = esp_camera_sensor_get();
    int r1, r2, r3, g, i;

    if (!s)
        return -1;

    switch (s->id.PID)
    {
    case OV2640_PID:
        /* Sensor bank (0x100): AEC[15:10]=REG45[5:0], AEC[9:2]=0x10,
         * AEC[1:0]=REG04[1:0]. Gain: each of bits 7..4 doubles it, bits 3..0
         * add sixteenths */
        r1 = s->get_reg(s, 0x145, 0x3f);
        r2 = s->get_reg(s, 0x110, 0xff);
        r3 = s->get_reg(s, 0x104, 0x03);
        g = s->get_reg(s, 0x100, 0xff);
        if (r1 < 0 || r2 < 0 || r3 < 0 || g < 0)
            return -1;
        *exposure = r1 << 10 | r2 << 2 | r3;
        *gain = 1 + (g & 0x0f) / 16.0;
        for (i = 4; i < 8; i++)
        {
            if (g & (1 << i))
                *gain *= 2;
        }
        return 0;
    case OV3660_PID:
    case OV5640_PID:
        /* Exposure in 0x3500-0x3502 (lines in bits [19:4]), gain in
         * 0x350a-0x350b (1/16 steps) */
        r1 = s->get_reg(s, 0x3500, 0x0f);
        r2 = s->get_reg(s, 0x3501, 0xff);
        r3 = s->get_reg(s, 0x3502, 0xf0);
        g = s->get_reg(s, 0x350a, 0x3ff);
        if (r1 < 0 || r2 < 0 || r3 < 0 || g < 0)
            return -1;
        *exposure = r1 << 12 | r2 << 4 | r3 >> 4;
        *gain = g / 16.0;
        return 0;
    default:
        return -1;
    }
}

static int resolution_to_frame_size(const char *resolution)
{
    struct {
        const char *name;
        int frame_size;
    } *p, resolutions[] = {
        { "96x96", FRAMESIZE_96X96 },
        { "160x120", FRAMESIZE_QQVGA },
        { "176x144", FRAMESIZE_QCIF },
        { "240x176", FRAMESIZE_HQVGA },
        { "240x240", FRAMESIZE_240X240 },
        { "320x240", FRAMESIZE_QVGA },
        { "400x296", FRAMESIZE_CIF },
        { "480x320", FRAMESIZE_HVGA },
        { "640x480", FRAMESIZE_VGA },
        { "800x600", FRAMESIZE_SVGA },
        { "1024x768", FRAMESIZE_XGA },
        { "1280x720", FRAMESIZE_HD },
        { "1280x1024", FRAMESIZE_SXGA },
        { "1600x1200", FRAMESIZE_UXGA },
        { "1920x1080", FRAMESIZE_FHD },
        { "720x1280", FRAMESIZE_P_HD },
        { "864x1536", FRAMESIZE_P_3MP },
        { "2048x1536", FRAMESIZE_QXGA },
        { "2560x1440", FRAMESIZE_QHD },
        { "2560x1600", FRAMESIZE_WQXGA },
        { "1080x1920", FRAMESIZE_P_FHD },
        { "2560x1920", FRAMESIZE_QSXGA },
        { NULL, FRAMESIZE_INVALID },
    };

    for (p = resolutions; p->name; p++)
    {
        if (!strcasecmp(p->name, resolution))
            break;
    }

    return p->frame_size;

}

uint32_t camera_capture_failures_get(int reset)
{
    uint32_t failures = capture_failures;

    if (reset)
        capture_failures = 0;

    return failures;
}

void camera_start(void)
{
    if (is_capturing)
        return;

    if (xSemaphoreGive(capture_semaphore) != pdTRUE )
        ESP_LOGE(TAG, "Failed starting camera");

    is_capturing = 1;
    ESP_LOGI(TAG, "Started camera capture");
}

void camera_stop(void)
{
    if (!is_capturing)
        return;

    if (xSemaphoreTake(capture_semaphore, pdMS_TO_TICKS(1000)) != pdTRUE)
        ESP_LOGE(TAG, "Failed stopping camera");

    is_capturing = 0;
    ESP_LOGI(TAG, "Stopped camera capture");
}

int camera_initialize(int pwdn, int reset, int xclk, int siod, int sioc, int d7,
    int d6, int d5, int d4, int d3, int d2, int d1, int d0, int vsync, int href,
    int pclk, const char *resolution, int fps, uint8_t vflip, uint8_t hmirror,
    int quality)
{
    sensor_t *s;
    camera_config_t camera_config = {
        .xclk_freq_hz = 20000000,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .fb_count = 2,
        .fb_location = CAMERA_FB_IN_PSRAM,
        /* Always send the most recent frame, not a stale buffered one */
        .grab_mode = CAMERA_GRAB_LATEST,
    };

    ESP_LOGD(TAG, "Initializing camera");

    camera_config.pin_pwdn = pwdn;
    camera_config.pin_reset = reset;
    camera_config.pin_xclk = xclk;
    camera_config.pin_sccb_sda = siod;
    camera_config.pin_sccb_scl = sioc;

    camera_config.pin_d7 = d7;
    camera_config.pin_d6 = d6;
    camera_config.pin_d5 = d5;
    camera_config.pin_d4 = d4;
    camera_config.pin_d3 = d3;
    camera_config.pin_d2 = d2;
    camera_config.pin_d1 = d1;
    camera_config.pin_d0 = d0;
    camera_config.pin_vsync = vsync;
    camera_config.pin_href = href;
    camera_config.pin_pclk = pclk;

    camera_config.frame_size = resolution_to_frame_size(resolution);
    camera_config.jpeg_quality = quality;

    if (camera_config.frame_size == FRAMESIZE_INVALID)
    {
        ESP_LOGE(TAG, "Invalid frame size: %s", resolution);
        return -1;
    }

    ESP_ERROR_CHECK(esp_camera_init(&camera_config));

    s = esp_camera_sensor_get();
    s->set_vflip(s, vflip);
    s->set_hmirror(s, hmirror);

    if (!(capture_semaphore = xSemaphoreCreateBinary()))
    {
        ESP_LOGE(TAG, "Failed creating semaphore");
        return -1;
    }

    if (xTaskCreatePinnedToCore(camera_capture_task, "camer_capture_task", 4096,
        (void *)fps, 5, NULL, 1) != pdPASS)
    {
        ESP_LOGE(TAG, "Failed creating capture task");
        return -1;
    }

    return 0;
}
