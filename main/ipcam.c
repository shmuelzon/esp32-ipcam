#include "audio_encoder.h"
#include "camera.h"
#include "config.h"
#include "eth.h"
#include "ha_discovery.h"
#include "homekey.h"
#include "httpd.h"
#include "log.h"
#include "microphone.h"
#include "motion_sensor.h"
#include "mqtt.h"
#include "ota.h"
#include "resolve.h"
#include "rtp.h"
#include "rtsp.h"
#include "wifi.h"
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_task_wdt.h>
#include <nvs.h>
#include <nvs_flash.h>
#include <mdns.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/timers.h>
#include <inttypes.h>
#include <ctype.h>
#include <string.h>

#define MAX_TOPIC_LEN 256
#define DIAGNOSTICS_INTERVAL_SEC 10
#define EVENT_QUEUE_LEN 32
/* Application level rollback, for devices whose bootloader doesn't support it
 * (or wasn't built with it): if we crash this many times in a row, each time
 * shortly after booting, boot the other OTA partition */
#define BOOT_CRASH_ROLLBACK_THRESHOLD 3
#define BOOT_CRASH_HEALTHY_SEC 120
#define BOOT_CRASH_MAGIC 0x43525348 /* "CRSH" */
static const char *TAG = "IPCAM";
/* Event queue statistics, for diagnostics */
static uint32_t events_dropped = 0;
static UBaseType_t event_queue_min_free = EVENT_QUEUE_LEN;
/* Survive software, panic and watchdog resets */
static RTC_NOINIT_ATTR uint32_t boot_crash_magic, boot_crash_count;

static uint8_t *device_mac_get(void)
{
    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        return eth_mac_get();
    case NETWORK_TYPE_WIFI:
    default:
        return wifi_mac_get();
    }
}

static const char *device_name_get(void)
{
    static const char *name = NULL;
    uint8_t *mac;

    if (name)
        return name;

    if ((name = config_network_hostname_get()))
        return name;

    mac = device_mac_get();
    name = malloc(14);
    sprintf((char *)name, "IPCAM-%02X%02X", mac[4], mac[5]);

    return name;
}

static const char *reset_reason_str(void)
{
    switch (esp_reset_reason())
    {
    case ESP_RST_POWERON: return "PowerOn";
    case ESP_RST_EXT: return "External";
    case ESP_RST_SW: return "Software";
    case ESP_RST_PANIC: return "Panic";
    case ESP_RST_INT_WDT: return "InterruptWatchdog";
    case ESP_RST_TASK_WDT: return "TaskWatchdog";
    case ESP_RST_WDT: return "Watchdog";
    case ESP_RST_DEEPSLEEP: return "DeepSleep";
    case ESP_RST_BROWNOUT: return "Brownout";
    case ESP_RST_SDIO: return "SDIO";
    case ESP_RST_USB: return "USB";
    case ESP_RST_JTAG: return "JTAG";
    case ESP_RST_EFUSE: return "Efuse";
    case ESP_RST_PWR_GLITCH: return "PowerGlitch";
    case ESP_RST_CPU_LOCKUP: return "CPULockup";
    default: return "Unknown";
    }
}

static void reset(void)
{
    wifi_disconnect();
    /* A clean restart, so it's reported as such (abort() is a crash) */
    esp_restart();
}

static void ip_address_get(char *buf, size_t size)
{
    esp_netif_t *netif = esp_netif_get_default_netif();
    esp_netif_ip_info_t ip_info = {};

    if (!netif || esp_netif_get_ip_info(netif, &ip_info) != ESP_OK ||
        !ip_info.ip.addr)
    {
        *buf = '\0';
        return;
    }

    snprintf(buf, size, IPSTR, IP2STR(&ip_info.ip));
}

/* Roll back to the previous firmware if this one keeps crashing */
static void boot_crash_check(void)
{
    esp_reset_reason_t reason = esp_reset_reason();
    const esp_partition_t *other;
    esp_app_desc_t desc;

    /* Only count crashes, not e.g. our own reboots when the network is down */
    if (boot_crash_magic != BOOT_CRASH_MAGIC ||
        (reason != ESP_RST_PANIC && reason != ESP_RST_INT_WDT &&
        reason != ESP_RST_TASK_WDT && reason != ESP_RST_WDT))
    {
        boot_crash_magic = BOOT_CRASH_MAGIC;
        boot_crash_count = 0;
        return;
    }

    if (++boot_crash_count < BOOT_CRASH_ROLLBACK_THRESHOLD)
    {
        ESP_LOGW(TAG, "Crashed %" PRIu32 " time(s) in a row", boot_crash_count);
        return;
    }

    boot_crash_count = 0;
    other = esp_ota_get_next_update_partition(NULL);
    if (!other || esp_ota_get_partition_description(other, &desc) != ESP_OK)
    {
        ESP_LOGE(TAG, "Crashing repeatedly but no other app to roll back to");
        return;
    }

    ESP_LOGE(TAG, "Crashed %d times in a row, rolling back to %s (%s)",
        BOOT_CRASH_ROLLBACK_THRESHOLD, desc.version, other->label);
    if (esp_ota_set_boot_partition(other) == ESP_OK)
        esp_restart();
    ESP_LOGE(TAG, "Failed rolling back");
}

/* Crashes only count if they happen soon after booting. Based on time, rather
 * than e.g. on connecting, so crashing once connected is covered as well */
static void boot_crash_healthy_check(void)
{
    if (esp_timer_get_time() > BOOT_CRASH_HEALTHY_SEC * 1000000LL)
        boot_crash_count = 0;
}

/* Bookkeeping functions */
static void diagnostics_publish(void)
{
    static int64_t last_publish = 0;
    char topic[MAX_TOPIC_LEN];
    static EXT_RAM_BSS_ATTR char buf[1024]; /* Only used by the IPCAM task */
    char ip[16];
    rtp_stats_t stats;
    wifi_stats_t wifi_stats;
    uint32_t capture_failures;
    int exposure = -1;
    float gain = -1;
    int64_t now = esp_timer_get_time();
    double interval;
    int len;

    /* Always reset the counters so each report covers a single interval */
    rtp_stats_get(&stats, 1);
    capture_failures = camera_capture_failures_get(1);
    wifi_stats_get(&wifi_stats);
    camera_sensor_status_get(&exposure, &gain);
    ip_address_get(ip, sizeof(ip));
    interval = last_publish ? (now - last_publish) / 1000000.0 :
        DIAGNOSTICS_INTERVAL_SEC;
    last_publish = now;

    if (!mqtt_is_connected())
        return;

    len = snprintf(buf, sizeof(buf),
        "{\"ip\":\"%s\",\"rssi\":%d,\"clients\":%d,\"resolution\":\"%s\","
        "\"quality\":%d,\"target_fps\":%d,\"fps\":%.1f,\"kbps\":%.0f,"
        "\"frame_avg\":%" PRIu32 ",\"frame_max\":%" PRIu32 ","
        "\"frames_dropped\":%" PRIu32 ",\"capture_failures\":%" PRIu32 ","
        "\"audio_pps\":%.1f,\"enomem_retries\":%" PRIu32 ","
        "\"send_errors\":%" PRIu32 ",\"free_heap\":%" PRIu32 ","
        "\"free_internal\":%u,\"min_free_internal\":%u,"
        "\"largest_internal\":%u,\"uptime\":%" PRId64 ","
        "\"wifi_disconnects\":%" PRIu32 ",\"wifi_last_reason\":%u,"
        "\"wifi_dhcp_timeouts\":%" PRIu32 ",\"wifi_driver_restarts\":%" PRIu32 ","
        "\"wifi_roams\":%" PRIu32 ",\"mqtt_queued\":%u,"
        "\"mqtt_dropped\":%" PRIu32 ",\"events_dropped\":%" PRIu32 ","
        "\"event_queue_min_free\":%u,"
        "\"reset_reason\":\"%s\",\"sensor\":\"%s\",\"exposure\":%d,"
        "\"gain\":%.2f}",
        ip, wifi_rssi_get(), rtsp_clients_playing_get(),
        config_camera_resolution_get(), config_camera_quality_get(),
        config_camera_fps_get(), stats.video_frames / interval,
        stats.video_bytes * 8 / interval / 1000,
        stats.video_frames ? stats.video_bytes / stats.video_frames : 0,
        stats.video_frame_max, stats.video_frames_dropped, capture_failures,
        stats.audio_packets / interval, stats.enomem_retries,
        stats.send_errors, esp_get_free_heap_size(),
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        now / 1000000, wifi_stats.disconnects, wifi_stats.last_reason,
        wifi_stats.dhcp_timeouts, wifi_stats.driver_restarts, wifi_stats.roams,
        mqtt_queued_publications_get(), mqtt_dropped_publications_get(),
        events_dropped, (unsigned)event_queue_min_free,
        reset_reason_str(), camera_sensor_name_get(), exposure, gain);
    if (len >= sizeof(buf))
        len = sizeof(buf) - 1;

    snprintf(topic, MAX_TOPIC_LEN, "%s/Diagnostics", device_name_get());
    mqtt_publish(topic, (uint8_t *)buf, len, 0, 0);
}

static void self_publish(void)
{
    static uint8_t prev_log_published = 0;
    char topic[MAX_TOPIC_LEN];
    char *payload;
    size_t len;

    /* Current status */
    payload = "Online";
    snprintf(topic, MAX_TOPIC_LEN, "%s/Status", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* App version */
    payload = IPCAM_VER;
    snprintf(topic, MAX_TOPIC_LEN, "%s/Version", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* Why we last booted, e.g. a crash or watchdog */
    payload = (char *)reset_reason_str();
    snprintf(topic, MAX_TOPIC_LEN, "%s/ResetReason", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* Config version */
    payload = config_version_get();
    snprintf(topic, MAX_TOPIC_LEN, "%s/ConfigVersion", device_name_get());
    mqtt_publish(topic, (uint8_t *)payload, strlen(payload),
        config_mqtt_qos_get(), config_mqtt_retained_get());

    /* The previous boot's last log lines, once per boot */
    if (!prev_log_published)
    {
        prev_log_published = 1;
        if ((payload = log_previous_boot_get(&len)))
        {
            snprintf(topic, MAX_TOPIC_LEN, "%s/PreviousBootLog",
                device_name_get());
            mqtt_publish(topic, (uint8_t *)payload, len, config_mqtt_qos_get(),
                config_mqtt_retained_get());
            free(payload);
        }
    }

    diagnostics_publish();
}

/* OTA functions */
static void ota_on_completed(ota_type_t type, ota_err_t err)
{
    ESP_LOGI(TAG, "Update completed: %s", ota_err_to_str(err));

    /* All done, restart */
    if (err == OTA_ERR_SUCCESS)
        reset();

    /* If upgrade failed, start stream again */
    camera_start();
    microphone_start();
}

static void _ota_on_completed(ota_type_t type, ota_err_t err);

static void ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx)
{
    char *url = malloc(len + 1);
    ota_type_t type = (ota_type_t)ctx;
    ota_err_t err;

    memcpy(url, payload, len);
    url[len] = '\0';
    ESP_LOGI(TAG, "Starting %s update from %s",
        type == OTA_TYPE_FIRMWARE ? "firmware" : "configuration", url);

    if ((err = ota_download(type, url, _ota_on_completed)) != OTA_ERR_SUCCESS)
        ESP_LOGE(TAG, "Failed updating: %s", ota_err_to_str(err));

    camera_stop();
    microphone_stop();
    free(url);
}

static void _ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx);

static void ota_subscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    /* Register for both a specific topic for this device and a general one */
    snprintf(topic, MAX_TOPIC_LEN, "%s/OTA/Firmware", device_name_get());
    mqtt_subscribe(topic, 0, _ota_on_mqtt, (void *)OTA_TYPE_FIRMWARE, NULL);
    mqtt_subscribe("IPCAM/OTA/Firmware", 0, _ota_on_mqtt,
        (void *)OTA_TYPE_FIRMWARE, NULL);

    snprintf(topic, MAX_TOPIC_LEN, "%s/OTA/Config", device_name_get());
    mqtt_subscribe(topic, 0, _ota_on_mqtt, (void *)OTA_TYPE_CONFIG, NULL);
    mqtt_subscribe("IPCAM/OTA/Config", 0, _ota_on_mqtt,
        (void *)OTA_TYPE_CONFIG, NULL);
}

static void ota_unsubscribe(void)
{
    char topic[27];

    sprintf(topic, "%s/OTA/Firmware", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("IPCAM/OTA/Firmware");

    sprintf(topic, "%s/OTA/Config", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("IPCAM/OTA/Config");
}

/* Management functions */
static void management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    if (len != 4 || strncmp((char *)payload, "true", len))
        return;

    reset();
}

static void management_on_capture_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    if (len == 4 && !strncmp((char *)payload, "true", len))
    {
        camera_start();
        microphone_start();
        return;
    }
    if (len == 5 && !strncmp((char *)payload, "false", len))
    {
        camera_stop();
        microphone_stop();
        return;
    }
}

static void _management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx);
static void _management_on_capture_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx);

static void management_subscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    snprintf(topic, MAX_TOPIC_LEN, "%s/Restart", device_name_get());
    mqtt_subscribe(topic, 0, _management_on_restart_mqtt, NULL, NULL);
    mqtt_subscribe("IPCAM/Restart", 0, _management_on_restart_mqtt, NULL,
        NULL);

    snprintf(topic, MAX_TOPIC_LEN, "%s/Capture", device_name_get());
    mqtt_subscribe(topic, 0, _management_on_capture_mqtt, NULL, NULL);
}

static void management_unsubscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    snprintf(topic, MAX_TOPIC_LEN, "%s/Capture", device_name_get());
    mqtt_unsubscribe(topic);

    snprintf(topic, MAX_TOPIC_LEN, "%s/Restart", device_name_get());
    mqtt_unsubscribe(topic);
    mqtt_unsubscribe("IPCAM/Restart");
}

/* Home Assistant functions */
static void ha_discovery(void)
{
    char ip[16];

    ip_address_get(ip, sizeof(ip));
    ha_discovery_publish(device_name_get(), device_mac_get(), ip,
        config_network_type_get() == NETWORK_TYPE_WIFI,
        config_motion_sensor_pin_get() != -1);
}

static void ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    if (len != 6 || strncmp((char *)payload, "online", len))
        return;

    ESP_LOGI(TAG, "Home Assistant started, re-publishing");
    ha_discovery();
    self_publish();
}

static void _ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx);

static void ha_subscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    /* Re-publish everything when Home Assistant (re)starts */
    if (!config_mqtt_ha_discovery_get())
        return;

    snprintf(topic, MAX_TOPIC_LEN, "%s" HA_STATUS_TOPIC_SUFFIX,
        config_mqtt_ha_prefix_get());
    mqtt_subscribe(topic, 0, _ha_on_status_mqtt, NULL, NULL);
}

static void ha_unsubscribe(void)
{
    char topic[MAX_TOPIC_LEN];

    if (!config_mqtt_ha_discovery_get())
        return;

    snprintf(topic, MAX_TOPIC_LEN, "%s" HA_STATUS_TOPIC_SUFFIX,
        config_mqtt_ha_prefix_get());
    mqtt_unsubscribe(topic);
}

/* HomeKey functions */
static void _homekey_on_lock_state_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx);

static void homekey_on_lock_state_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    static const struct {
        const char *name;
        homekey_lock_state_t current;
        homekey_lock_state_t target;
    } *p, states[] = {
        /* Home Assistant lock states */
        { "locked", HOMEKEY_LOCK_STATE_SECURED, HOMEKEY_LOCK_STATE_SECURED },
        { "unlocked", HOMEKEY_LOCK_STATE_UNSECURED, HOMEKEY_LOCK_STATE_UNSECURED },
        { "locking", HOMEKEY_LOCK_STATE_UNSECURED, HOMEKEY_LOCK_STATE_SECURED },
        { "unlocking", HOMEKEY_LOCK_STATE_SECURED, HOMEKEY_LOCK_STATE_UNSECURED },
        { "open", HOMEKEY_LOCK_STATE_UNSECURED, HOMEKEY_LOCK_STATE_UNSECURED },
        { "opening", HOMEKEY_LOCK_STATE_UNSECURED, HOMEKEY_LOCK_STATE_UNSECURED },
        { "jammed", HOMEKEY_LOCK_STATE_JAMMED, HOMEKEY_LOCK_STATE_UNKNOWN },
        { NULL, HOMEKEY_LOCK_STATE_UNKNOWN, HOMEKEY_LOCK_STATE_UNKNOWN },
    };
    char state[16];
    size_t i, j = 0;

    /* Be lenient, ignore quotes (e.g. JSON encoded strings), spaces and case */
    for (i = 0; i < len && j < sizeof(state) - 1; i++)
    {
        if (payload[i] != '"' && !isspace(payload[i]))
            state[j++] = tolower(payload[i]);
    }
    state[j] = '\0';

    for (p = states; p->name; p++)
    {
        if (!strcmp(p->name, state))
            break;
    }

    ESP_LOGI(TAG, "Lock state: %s", state);
    homekey_lock_state_set(p->current, p->target);
}

static void homekey_subscribe(void)
{
    const char *topic = config_homekey_lock_state_topic_get();

    if (!config_homekey_setup_code_get() || !topic)
        return;

    mqtt_subscribe(topic, 0, _homekey_on_lock_state_mqtt, NULL, NULL);
}

static void homekey_unsubscribe(void)
{
    const char *topic = config_homekey_lock_state_topic_get();

    if (!config_homekey_setup_code_get() || !topic)
        return;

    mqtt_unsubscribe(topic);
}

static void homekey_on_tap(const char *issuer_id, const char *endpoint_id)
{
    char topic[MAX_TOPIC_LEN];
    char payload[256];
    int len;

    len = snprintf(payload, sizeof(payload),
        "{\"issuerId\":\"%s\",\"endpointId\":\"%s\"}", issuer_id, endpoint_id);
    if (len >= sizeof(payload))
    {
        ESP_LOGE(TAG, "HomeKey tap payload too long");
        return;
    }
    snprintf(topic, MAX_TOPIC_LEN, "%s/HomeKey/Tap", device_name_get());
    /* Never queue: a tap replayed after an outage could unlock the door long
     * after whoever tapped has gone */
    if (mqtt_publish_now(topic, (uint8_t *)payload, len,
        config_mqtt_qos_get(), 0))
    {
        ESP_LOGW(TAG, "Not connected, HomeKey tap ignored");
    }
}

static void homekey_on_target_state(homekey_lock_state_t target,
    const char *issuer_id)
{
    char topic[MAX_TOPIC_LEN];
    char payload[128];
    int len;

    len = snprintf(payload, sizeof(payload),
        "{\"action\":\"%s\",\"issuerId\":%s%s%s}",
        target == HOMEKEY_LOCK_STATE_SECURED ? "lock" : "unlock",
        issuer_id ? "\"" : "", issuer_id ? : "null", issuer_id ? "\"" : "");
    if (len >= sizeof(payload))
    {
        ESP_LOGE(TAG, "HomeKey request payload too long");
        return;
    }

    snprintf(topic, MAX_TOPIC_LEN, "%s/HomeKey/Request", device_name_get());
    /* Never queue: a lock/unlock request replayed after an outage would act
     * on a stale request */
    if (mqtt_publish_now(topic, (uint8_t *)payload, len,
        config_mqtt_qos_get(), 0))
    {
        ESP_LOGW(TAG, "Not connected, HomeKey %s request ignored",
            target == HOMEKEY_LOCK_STATE_SECURED ? "lock" : "unlock");
    }
}

/* Camera functions */
static void cleanup(void)
{
    ha_unsubscribe();
    homekey_unsubscribe();
    ota_unsubscribe();
    management_unsubscribe();
}

/* Network callback functions */
static void network_on_connected(void)
{
    char status_topic[MAX_TOPIC_LEN];

    log_start(config_log_host_get(), config_log_port_get());
    ESP_LOGI(TAG, "Connected to the network, connecting to MQTT");
    snprintf(status_topic, MAX_TOPIC_LEN, "%s/Status", device_name_get());

    mqtt_connect(config_mqtt_host_get(), config_mqtt_port_get(),
        config_mqtt_client_id_get(), config_mqtt_username_get(),
        config_mqtt_password_get(), config_mqtt_ssl_get(),
        config_mqtt_server_cert_get(), config_mqtt_client_cert_get(),
        config_mqtt_client_key_get(), status_topic, "Offline",
        config_mqtt_qos_get(), config_mqtt_retained_get());
    camera_start();
    microphone_start();
}

static void network_on_disconnected(void)
{
    log_stop();
    ESP_LOGI(TAG, "Disconnected from the network, stopping MQTT");
    mqtt_disconnect();
    /* We don't get notified when manually stopping MQTT */
    cleanup();
    camera_stop();
    microphone_stop();
}

/* MQTT callback functions */
static void mqtt_on_connected(void)
{
    ESP_LOGI(TAG, "Connected to MQTT");
    ha_discovery();
    self_publish();
    ota_subscribe();
    management_subscribe();
    homekey_subscribe();
    ha_subscribe();
}

static void mqtt_on_disconnected(void)
{
    static uint8_t num_disconnections = 0;

    ESP_LOGI(TAG, "Disconnected from MQTT");
    cleanup();

    if (++num_disconnections % 3 == 0)
    {
        ESP_LOGI(TAG,
            "Failed connecting to MQTT 3 times, reconnecting to the network");
        wifi_reconnect();
    }
}

/* Motion sensor callback functions */
static void motion_sensor_on_trigger(int pin, int level)
{
    char topic[MAX_TOPIC_LEN];
    char *payload = "false";
    size_t len = 5;

    snprintf(topic, MAX_TOPIC_LEN, "%s/MotionDetected", device_name_get());
    if (level)
    {
        payload = "true";
        len = 4;
    }
    ESP_LOGI(TAG, "Motion detected: %s", payload);
    mqtt_publish(topic, (uint8_t *)payload, len, config_mqtt_qos_get(),
        config_mqtt_retained_get());
}

/* IPCAM task and event callbacks */
typedef enum {
    EVENT_TYPE_DIAGNOSTICS_TIMER,
    EVENT_TYPE_NETWORK_CONNECTED,
    EVENT_TYPE_NETWORK_DISCONNECTED,
    EVENT_TYPE_OTA_MQTT,
    EVENT_TYPE_OTA_STARTED,
    EVENT_TYPE_OTA_COMPLETED,
    EVENT_TYPE_HTTPD_RESET_REQUESTED,
    EVENT_TYPE_MANAGEMENT_RESTART_MQTT,
    EVENT_TYPE_MANAGEMENT_CAPTURE_MQTT,
    EVENT_TYPE_MQTT_CONNECTED,
    EVENT_TYPE_MQTT_DISCONNECTED,
    EVENT_TYPE_MOTION_SENSOR_TRIGGERED,
    EVENT_TYPE_HOMEKEY_LOCK_STATE_MQTT,
    EVENT_TYPE_HOMEKEY_TAP,
    EVENT_TYPE_HOMEKEY_TARGET_STATE,
    EVENT_TYPE_HA_STATUS_MQTT,
} event_type_t;

typedef struct {
    event_type_t type;
    union {
        struct {
            ota_type_t type;
            ota_err_t err;
        } ota_completed;
        struct {
            char *topic;
            uint8_t *payload;
            size_t len;
            void *ctx;
        } mqtt_message;
        struct {
            int pin;
            int level;
        } motion_sensor_triggered;
        struct {
            char *issuer_id;
            char *endpoint_id;
        } homekey_tap;
        struct {
            homekey_lock_state_t target;
            char *issuer_id;
        } homekey_target_state;
    };
} event_t;

/* The event queue is drained by a single task. Producers are the MQTT client's
 * task, the network event loop, timers, the web server and HomeKit, none of
 * which may be blocked indefinitely: the MQTT task holds the client's lock while
 * calling us, so blocking it on a full queue while our task waits for that same
 * lock (e.g. when publishing) is a deadlock. And a blocked event loop never
 * handles Wi-Fi reconnections. So never wait forever */
#define EVENT_QUEUE_LOW_PRIO_MIN_FREE 16
#define EVENT_POST_TIMEOUT_MS 5000

typedef enum {
    EVENT_PRIO_LOW, /* May be dropped if the queue is getting full */
    EVENT_PRIO_NORMAL,
    EVENT_PRIO_STATE, /* We can't keep working correctly without it */
} event_prio_t;

static QueueHandle_t event_queue;
static volatile uint8_t state_event_dropped = 0;

static void event_free(event_t *event)
{
    switch (event->type)
    {
    case EVENT_TYPE_OTA_MQTT:
    case EVENT_TYPE_MANAGEMENT_RESTART_MQTT:
    case EVENT_TYPE_MANAGEMENT_CAPTURE_MQTT:
    case EVENT_TYPE_HOMEKEY_LOCK_STATE_MQTT:
    case EVENT_TYPE_HA_STATUS_MQTT:
        free(event->mqtt_message.topic);
        free(event->mqtt_message.payload);
        break;
    case EVENT_TYPE_HOMEKEY_TAP:
        free(event->homekey_tap.issuer_id);
        free(event->homekey_tap.endpoint_id);
        break;
    case EVENT_TYPE_HOMEKEY_TARGET_STATE:
        free(event->homekey_target_state.issuer_id);
        break;
    default:
        break;
    }

    free(event);
}

/* Queue an event for the IPCAM task, never blocking indefinitely (see
 * EVENT_QUEUE_LEN). Takes ownership of the event */
static void event_post(event_t *event, event_prio_t prio)
{
    event_type_t type = event->type;
    UBaseType_t free_slots = uxQueueSpacesAvailable(event_queue);

    if (free_slots < event_queue_min_free)
        event_queue_min_free = free_slots;

    if (prio == EVENT_PRIO_LOW && free_slots < EVENT_QUEUE_LOW_PRIO_MIN_FREE)
        goto drop;

    if (xQueueSend(event_queue, &event, prio == EVENT_PRIO_LOW ? 0 :
        pdMS_TO_TICKS(EVENT_POST_TIMEOUT_MS)) == pdTRUE)
    {
        return;
    }

    ESP_LOGE(TAG, "Event queue is full, dropping event %d", type);
    if (prio == EVENT_PRIO_STATE)
        state_event_dropped = 1;

drop:
    events_dropped++;
    event_free(event);
}

static void ipcam_handle_event(event_t *event)
{
    switch (event->type)
    {
    case EVENT_TYPE_DIAGNOSTICS_TIMER:
        boot_crash_healthy_check();
        diagnostics_publish();
        break;
    case EVENT_TYPE_NETWORK_CONNECTED:
        network_on_connected();
        break;
    case EVENT_TYPE_NETWORK_DISCONNECTED:
        network_on_disconnected();
        break;
    case EVENT_TYPE_OTA_MQTT:
        ota_on_mqtt(event->mqtt_message.topic, event->mqtt_message.payload,
            event->mqtt_message.len, event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_OTA_STARTED:
        ESP_LOGI(TAG, "OTA started, pausing capture");
        camera_stop();
        microphone_stop();
        break;
    case EVENT_TYPE_OTA_COMPLETED:
        ota_on_completed(event->ota_completed.type, event->ota_completed.err);
        break;
    case EVENT_TYPE_HTTPD_RESET_REQUESTED:
        reset();
        break;
    case EVENT_TYPE_MANAGEMENT_RESTART_MQTT:
        management_on_restart_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_MANAGEMENT_CAPTURE_MQTT:
        management_on_capture_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_MQTT_CONNECTED:
        mqtt_on_connected();
        break;
    case EVENT_TYPE_MQTT_DISCONNECTED:
        mqtt_on_disconnected();
        break;
    case EVENT_TYPE_MOTION_SENSOR_TRIGGERED:
        motion_sensor_on_trigger(event->motion_sensor_triggered.pin,
            event->motion_sensor_triggered.level);
        break;
    case EVENT_TYPE_HOMEKEY_LOCK_STATE_MQTT:
        homekey_on_lock_state_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    case EVENT_TYPE_HOMEKEY_TAP:
        homekey_on_tap(event->homekey_tap.issuer_id,
            event->homekey_tap.endpoint_id);
        break;
    case EVENT_TYPE_HOMEKEY_TARGET_STATE:
        homekey_on_target_state(event->homekey_target_state.target,
            event->homekey_target_state.issuer_id);
        break;
    case EVENT_TYPE_HA_STATUS_MQTT:
        ha_on_status_mqtt(event->mqtt_message.topic,
            event->mqtt_message.payload, event->mqtt_message.len,
            event->mqtt_message.ctx);
        break;
    }

    event_free(event);
}

static void ipcam_task(void *pvParameter)
{
    event_t *event;

    /* The diagnostics timer queues an event every few seconds, so if this task
     * stops processing events for a long time, it's stuck. Have the task
     * watchdog reboot us rather than staying up as a zombie */
    esp_task_wdt_add(NULL);

    while (1)
    {
        esp_task_wdt_reset();
        if (state_event_dropped)
        {
            /* E.g. we don't know we're connected, so we'd never subscribe */
            ESP_LOGE(TAG, "Missed a connection state change, restarting");
            reset();
        }
        if (xQueueReceive(event_queue, &event, pdMS_TO_TICKS(5000)) != pdTRUE)
            continue;

        ipcam_handle_event(event);
    }

    vTaskDelete(NULL);
}

static void diagnostics_timer_cb(TimerHandle_t xTimer)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_DIAGNOSTICS_TIMER;

    ESP_LOGD(TAG, "Queuing event DIAGNOSTICS_TIMER");
    event_post(event, EVENT_PRIO_LOW);
}

static int start_ipcam_task(void)
{
    TimerHandle_t diagnostics_timer;

    if (!(event_queue = xQueueCreate(EVENT_QUEUE_LEN, sizeof(event_t *))))
        return -1;

    /* Publishing everything on connection left just ~650 bytes out of 4KB */
    if (xTaskCreatePinnedToCore(ipcam_task, "ipcam_task", 6144, NULL, 5, NULL,
        1) != pdPASS)
    {
        return -1;
    }


    diagnostics_timer = xTimerCreate("diagnostics",
        pdMS_TO_TICKS(DIAGNOSTICS_INTERVAL_SEC * 1000), pdTRUE, NULL,
        diagnostics_timer_cb);
    xTimerStart(diagnostics_timer, 0);

    return 0;
}

static void _mqtt_on_message(event_type_t type, const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    event_t *event = malloc(sizeof(*event));

    event->type = type;
    event->mqtt_message.topic = strdup(topic);
    event->mqtt_message.payload = malloc(len);
    memcpy(event->mqtt_message.payload, payload, len);
    event->mqtt_message.len = len;
    event->mqtt_message.ctx = ctx;

    ESP_LOGD(TAG, "Queuing event MQTT message %d (%s, %p, %u, %p)", type, topic,
        payload, len, ctx);
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _network_on_connected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_NETWORK_CONNECTED;

    ESP_LOGD(TAG, "Queuing event NETWORK_CONNECTED");
    event_post(event, EVENT_PRIO_STATE);
}

static void _network_on_disconnected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_NETWORK_DISCONNECTED;

    ESP_LOGD(TAG, "Queuing event NETWORK_DISCONNECTED");
    event_post(event, EVENT_PRIO_STATE);
}

static void _ota_on_mqtt(const char *topic, const uint8_t *payload, size_t len,
    void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_OTA_MQTT, topic, payload, len, ctx);
}

static void _ota_on_completed(ota_type_t type, ota_err_t err)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_OTA_COMPLETED;
    event->ota_completed.type = type;
    event->ota_completed.err = err;

    ESP_LOGD(TAG, "Queuing event OTA_COMPLETED (%d, %d)", type, err);
    event_post(event, EVENT_PRIO_STATE);
}

static void _httpd_on_ota_started(ota_type_t type)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_OTA_STARTED;

    ESP_LOGD(TAG, "Queuing event OTA_STARTED (%d)", type);
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _httpd_on_reset_requested(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_HTTPD_RESET_REQUESTED;

    ESP_LOGD(TAG, "Queuing event HTTPD_RESET_REQUESTED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _management_on_restart_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_MANAGEMENT_RESTART_MQTT, topic, payload, len,
        ctx);
}

static void _management_on_capture_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_MANAGEMENT_CAPTURE_MQTT, topic, payload, len,
        ctx);
}

static void _mqtt_on_connected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_MQTT_CONNECTED;

    ESP_LOGD(TAG, "Queuing event MQTT_CONNECTED");
    event_post(event, EVENT_PRIO_STATE);
}

static void _mqtt_on_disconnected(void)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_MQTT_DISCONNECTED;

    ESP_LOGD(TAG, "Queuing event MQTT_DISCONNECTED");
    event_post(event, EVENT_PRIO_STATE);
}

static void _motion_sensor_triggered(int pin, int level)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_MOTION_SENSOR_TRIGGERED;
    event->motion_sensor_triggered.pin = pin;
    event->motion_sensor_triggered.level = level;

    ESP_LOGD(TAG, "Queuing event MOTION_SENSOR_TRIGGERED");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _homekey_on_lock_state_mqtt(const char *topic,
    const uint8_t *payload, size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_HOMEKEY_LOCK_STATE_MQTT, topic, payload, len,
        ctx);
}

static void _ha_on_status_mqtt(const char *topic, const uint8_t *payload,
    size_t len, void *ctx)
{
    _mqtt_on_message(EVENT_TYPE_HA_STATUS_MQTT, topic, payload, len, ctx);
}

static char *bytes_to_hex(const uint8_t *data, size_t len)
{
    char *hex = malloc(len * 2 + 1);
    size_t i;

    for (i = 0; i < len; i++)
        sprintf(hex + i * 2, "%02X", data[i]);
    hex[len * 2] = '\0';

    return hex;
}

static void _homekey_on_tap(const uint8_t *issuer_id, size_t issuer_id_len,
    const uint8_t *endpoint_id, size_t endpoint_id_len)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_HOMEKEY_TAP;
    event->homekey_tap.issuer_id = bytes_to_hex(issuer_id, issuer_id_len);
    event->homekey_tap.endpoint_id = bytes_to_hex(endpoint_id, endpoint_id_len);

    ESP_LOGD(TAG, "Queuing event HOMEKEY_TAP");
    event_post(event, EVENT_PRIO_NORMAL);
}

static void _homekey_on_target_state(homekey_lock_state_t target,
    const uint8_t *issuer_id, size_t issuer_id_len)
{
    event_t *event = malloc(sizeof(*event));

    event->type = EVENT_TYPE_HOMEKEY_TARGET_STATE;
    event->homekey_target_state.target = target;
    event->homekey_target_state.issuer_id =
        issuer_id ? bytes_to_hex(issuer_id, issuer_id_len) : NULL;

    ESP_LOGD(TAG, "Queuing event HOMEKEY_TARGET_STATE");
    event_post(event, EVENT_PRIO_NORMAL);
}


void app_main()
{
    int config_failed;

    /* Init logging, first so everything is kept for the next boot */
    ESP_ERROR_CHECK(log_initialize());

    /* Initialize NVS */
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    ESP_LOGI(TAG, "Version: %s", IPCAM_VER);
    boot_crash_check();

    /* Init configuration */
    config_failed = config_initialize();

    /* Init OTA */
    ESP_ERROR_CHECK(ota_initialize());

    /* Init Network */
    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        /* Init Ethernet */
        ESP_ERROR_CHECK(eth_initialize());
        eth_hostname_set(device_name_get());
        eth_set_on_connected_cb(_network_on_connected);
        eth_set_on_disconnected_cb(_network_on_disconnected);
        break;
    case NETWORK_TYPE_WIFI:
        /* Init Wi-Fi */
        ESP_ERROR_CHECK(wifi_initialize());
        wifi_hostname_set(device_name_get());
        wifi_set_on_connected_cb(_network_on_connected);
        wifi_set_on_disconnected_cb(_network_on_disconnected);
        break;
    }

    /* Init mDNS */
    ESP_ERROR_CHECK(mdns_init());
    mdns_hostname_set(device_name_get());

    /* Init name resolver */
    ESP_ERROR_CHECK(resolve_initialize());

    /* Init MQTT */
    ESP_ERROR_CHECK(mqtt_initialize());
    mqtt_set_on_connected_cb(_mqtt_on_connected);
    mqtt_set_on_disconnected_cb(_mqtt_on_disconnected);

    /* Init web server */
    ESP_ERROR_CHECK(httpd_initialize());
    httpd_set_on_ota_started_cb(_httpd_on_ota_started);
    httpd_set_on_ota_completed_cb(_ota_on_completed);
    httpd_set_on_reset_requested_cb(_httpd_on_reset_requested);

    /* Init motion sensor */
    ESP_ERROR_CHECK(motion_sensor_initialize(config_motion_sensor_pin_get()));
    motion_sensor_set_on_trigger(_motion_sensor_triggered);

    /* Init camera */
    ESP_ERROR_CHECK(camera_initialize(config_camera_pin_pwdn_get(),
        config_camera_pin_reset_get(), config_camera_pin_xclk_get(),
        config_camera_pin_siod_get(), config_camera_pin_sioc_get(),
        config_camera_pin_d7_get(), config_camera_pin_d6_get(),
        config_camera_pin_d5_get(), config_camera_pin_d4_get(),
        config_camera_pin_d3_get(), config_camera_pin_d2_get(),
        config_camera_pin_d1_get(), config_camera_pin_d0_get(),
        config_camera_pin_vsync_get(), config_camera_pin_href_get(),
        config_camera_pin_pclk_get(), config_camera_resolution_get(),
        config_camera_fps_get(), config_camera_vertical_flip_get(),
        config_camera_horizontal_mirror_get(), config_camera_quality_get()));
    /* Optional sensor tuning (exposure, gain, white balance, ...) */
    camera_settings_apply(config_camera_setting_get);

    /* Init microphone */
    ESP_ERROR_CHECK(microphone_initialize(config_microphone_clk_get(),
        config_microphone_din_get(), config_microphone_sample_rate_get()));

    /* Init audio encoder, if needed */
    if (config_microphone_clk_get() != -1 &&
        config_microphone_din_get() != -1)
    {
        ESP_ERROR_CHECK(audio_encoder_initialize(AUDIO_CODEC_OPUS,
            config_microphone_sample_rate_get()));
    }

    /* Init RTP and the RTSP server controlling it */
    ESP_ERROR_CHECK(rtp_initialize());
    ESP_ERROR_CHECK(rtsp_initialize(config_rtsp_port_get(), device_name_get(),
        config_microphone_clk_get() != -1 &&
        config_microphone_din_get() != -1));

    /* Start IPCAM task */
    ESP_ERROR_CHECK(start_ipcam_task());

    /* Init HomeKey, if configured */
    if (config_homekey_setup_code_get())
    {
        ESP_ERROR_CHECK(homekey_initialize(device_name_get(), device_name_get(),
            config_homekey_setup_code_get(), config_homekey_setup_id_get(),
            config_homekey_hardware_finish_get(), config_homekey_nfc_sck_get(),
            config_homekey_nfc_miso_get(), config_homekey_nfc_mosi_get(),
            config_homekey_nfc_cs_get()));
        homekey_set_on_tap_cb(_homekey_on_tap);
        homekey_set_on_target_state_cb(_homekey_on_target_state);
    }

    /* Failed to load configuration or it wasn't set, create access point. An
     * Ethernet configuration doesn't need (and doesn't initialize) Wi-Fi */
    if (config_failed || (config_network_type_get() == NETWORK_TYPE_WIFI &&
        !strcmp(config_network_wifi_ssid_get() ? : "", "MY_SSID")))
    {
        wifi_start_ap(device_name_get(), NULL);
        return;
    }

    switch (config_network_type_get())
    {
    case NETWORK_TYPE_ETH:
        eth_connect(eth_phy_atophy(config_network_eth_phy_get()),
            config_network_eth_phy_power_pin_get());
        break;
    case NETWORK_TYPE_WIFI:
        /* Start by connecting to network */
        wifi_connect(config_network_wifi_ssid_get(), config_network_wifi_password_get(),
            wifi_eap_atomethod(config_eap_method_get()),
            config_eap_identity_get(),
            config_eap_username_get(), config_eap_password_get(),
            config_eap_ca_cert_get(), config_eap_client_cert_get(),
            config_eap_client_key_get());
        break;
    }
}
