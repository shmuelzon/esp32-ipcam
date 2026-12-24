#include "httpd.h"
#include "config.h"
#include "camera.h"
#include "httpd_static_files.h"
#include "wifi.h"
#include <esp_heap_caps.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_timer.h>
#include "ota.h"
#include <esp_camera.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_http_server.h>
#include <cJSON.h>
#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <inttypes.h>
#include <unistd.h>

static const char *TAG = "HTTPD";
#define UPLOAD_RECV_ATTEMPTS 6

/* Internal state */
static httpd_handle_t server = NULL;

/* Callback functions */
static httpd_on_ota_started_cb_t on_ota_started_cb = NULL;
static httpd_on_ota_completed_cb_t on_ota_completed_cb = NULL;
static httpd_on_reset_requested_cb_t on_reset_requested_cb = NULL;

void httpd_set_on_ota_started_cb(httpd_on_ota_started_cb_t cb)
{
    on_ota_started_cb = cb;
}

void httpd_set_on_ota_completed_cb(httpd_on_ota_completed_cb_t cb)
{
    on_ota_completed_cb = cb;
}

void httpd_set_on_reset_requested_cb(httpd_on_reset_requested_cb_t cb)
{
    on_reset_requested_cb = cb;
}

static void delayed_restart_timer_cb(TimerHandle_t xTimer)
{
    xTimerDelete(xTimer, 0);
    on_reset_requested_cb();
}

static esp_err_t restart_handler(httpd_req_t *req)
{
    if (!on_reset_requested_cb)
    {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    TimerHandle_t delayed_restart_timer = xTimerCreate("delayed_restart",
        pdMS_TO_TICKS(1000), pdFALSE, NULL, delayed_restart_timer_cb);

    httpd_resp_sendstr(req, "OK");
    xTimerStart(delayed_restart_timer, 0);

    return ESP_OK;
}

static esp_err_t status_handler(httpd_req_t *req)
{
    esp_err_t ret;
    char *response_str;
    cJSON *response = cJSON_CreateObject();

    const char *hostname = NULL;
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");

    if (!netif)
        netif = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (netif)
        esp_netif_get_hostname(netif, &hostname);

    cJSON_AddStringToObject(response, "version", IPCAM_VER);
    cJSON_AddStringToObject(response, "hostname", hostname ? hostname : "");
    cJSON_AddNumberToObject(response, "uptime", esp_timer_get_time() / 1000000);
    cJSON_AddNumberToObject(response, "rssi", wifi_rssi_get());
    cJSON_AddNumberToObject(response, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(response, "free_internal",
        heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    response_str = cJSON_PrintUnformatted(response);
    httpd_resp_set_type(req, "application/json");
    ret = httpd_resp_sendstr(req, response_str);

    cJSON_free(response_str);
    cJSON_Delete(response);
    return ret;
}

static int register_management_routes(httpd_handle_t server)
{
    httpd_uri_t uri_restart = {
        .uri      = "/restart",
        .method   = HTTP_POST,
        .handler  = restart_handler,
        .user_ctx = NULL,
    };
    httpd_uri_t uri_status = {
        .uri      = "/status",
        .method   = HTTP_GET,
        .handler  = status_handler,
        .user_ctx = NULL,
    };

    httpd_register_uri_handler(server, &uri_restart);
    httpd_register_uri_handler(server, &uri_status);

    return 0;
}

esp_err_t still_handler(httpd_req_t *req)
{
    camera_fb_t * fb = NULL;

    fb = esp_camera_fb_get();
    if (!fb) {
        ESP_LOGE(TAG, "Camera capture failed");
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "Content-Disposition", "inline; filename=still.jpg");
    httpd_resp_send(req, (const char *)fb->buf, fb->len);

    esp_camera_fb_return(fb);

    return ESP_OK;
}

/* Live sensor tuning, e.g. GET /camera/control?var=wb_mode&val=1 (val=auto for
 * exposure/gain). Not persisted, put the final values in config.json */
static esp_err_t camera_control_handler(httpd_req_t *req)
{
    char query[96], var[32], val[16];
    int value;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "var", var, sizeof(var)) != ESP_OK ||
        httpd_query_key_value(query, "val", val, sizeof(val)) != ESP_OK)
    {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "var/val");
    }

    value = !strcmp(val, "auto") ? CAMERA_SETTING_AUTO : atoi(val);
    if (camera_setting_set(var, value))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unsupported");

    return httpd_resp_sendstr(req, "OK");
}

/* GET /camera/reg?addr=0x5381[&mask=0xff][&val=0x20] reads (and writes) a raw
 * sensor register */
static esp_err_t camera_reg_handler(httpd_req_t *req)
{
    char query[96], buf[16], response[64];
    int reg, mask = 0xff, ret;

    if (httpd_req_get_url_query_str(req, query, sizeof(query)) != ESP_OK ||
        httpd_query_key_value(query, "addr", buf, sizeof(buf)) != ESP_OK)
    {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "addr");
    }
    reg = strtol(buf, NULL, 0);
    if (httpd_query_key_value(query, "mask", buf, sizeof(buf)) == ESP_OK)
        mask = strtol(buf, NULL, 0);
    if (httpd_query_key_value(query, "val", buf, sizeof(buf)) == ESP_OK &&
        camera_reg_set(reg, mask, strtol(buf, NULL, 0)) < 0)
    {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "write failed");
    }

    if ((ret = camera_reg_get(reg, mask)) < 0)
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "read failed");

    snprintf(response, sizeof(response), "{\"addr\":%d,\"value\":%d}", reg, ret);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, response);
}

static esp_err_t camera_status_handler(httpd_req_t *req)
{
    char buf[640];

    if (camera_settings_json(buf, sizeof(buf)) < 0)
        return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static int register_camera_routes(httpd_handle_t server)
{
    httpd_uri_t uri_control = {
        .uri      = "/camera/control",
        .method   = HTTP_GET,
        .handler  = camera_control_handler,
    };
    httpd_uri_t uri_camera_status = {
        .uri      = "/camera/status",
        .method   = HTTP_GET,
        .handler  = camera_status_handler,
    };

    httpd_uri_t uri_camera_reg = {
        .uri      = "/camera/reg",
        .method   = HTTP_GET,
        .handler  = camera_reg_handler,
    };

    httpd_register_uri_handler(server, &uri_control);
    httpd_register_uri_handler(server, &uri_camera_status);
    httpd_register_uri_handler(server, &uri_camera_reg);

    httpd_uri_t uri_still = {
        .uri      = "/still",
        .method   = HTTP_GET,
        .handler  = still_handler,
        .user_ctx = NULL,
    };

    httpd_register_uri_handler(server, &uri_still);

    return 0;
}

static void ota_delayed_reset_timer_cb(TimerHandle_t xTimer)
{
    if (!on_ota_completed_cb)
        return;

    on_ota_completed_cb((ota_type_t)pvTimerGetTimerID(xTimer), OTA_ERR_SUCCESS);
    xTimerDelete(xTimer, 0);
}

/* Receive the next part of an uploaded file. Short stalls are fine, but don't
 * wait forever for a client that disappeared without closing the connection:
 * all requests are handled by a single task, so none would be served anymore */
static int upload_recv(httpd_req_t *req, char *buf, size_t len)
{
    int i, ret = HTTPD_SOCK_ERR_TIMEOUT;

    /* Each attempt times out after recv_wait_timeout (5) seconds */
    for (i = 0; i < UPLOAD_RECV_ATTEMPTS && ret == HTTPD_SOCK_ERR_TIMEOUT; i++)
        ret = httpd_req_recv(req, buf, len);

    if (ret == HTTPD_SOCK_ERR_TIMEOUT)
        ESP_LOGE(TAG, "Upload stalled, giving up");

    return ret;
}

static esp_err_t ota_handler(httpd_req_t *req)
{
    ota_type_t ota_type = (ota_type_t)req->user_ctx;
    char buf[2048];
    int ret;
    size_t total_received = 0;
    TimerHandle_t delayed_reset_timer = NULL;

    ESP_LOGD(TAG, "Handling route for OTA type %d", ota_type);

    if ((ret = ota_open(ota_type)))
    {
        ESP_LOGE(TAG, "Failed starting OTA: %s", ota_err_to_str(ret));
        return httpd_resp_send_500(req);
    }
    /* Let the application make room, e.g. stop streaming. While flash is being
     * written PSRAM isn't accessible, so network buffers come from internal RAM
     * which is easily exhausted when streaming at the same time */
    if (on_ota_started_cb)
        on_ota_started_cb(ota_type);
    while (req->content_len - total_received > 0)
    {
        if ((ret = upload_recv(req, buf, 2048)) <= 0)
            break;
        total_received += ret;
        if ((ret = ota_write((uint8_t *)buf, ret)))
        {
            ESP_LOGE(TAG, "Failed writing OTA: %s", ota_err_to_str(ret));
            break;
        }
    }
    if ((ret = ota_close()))
    {
        ESP_LOGE(TAG, "Failed completing OTA: %s", ota_err_to_str(ret));
        /* Let the application resume, e.g. restart streaming */
        if (on_ota_completed_cb)
            on_ota_completed_cb(ota_type, (ota_err_t)ret);
        return httpd_resp_send_500(req);
    }
    httpd_resp_sendstr(req, "OK");

    delayed_reset_timer = xTimerCreate("delayed_reset", pdMS_TO_TICKS(1000),
        pdFALSE, (void *)ota_type, ota_delayed_reset_timer_cb);
    xTimerStart(delayed_reset_timer, 0);

    return ESP_OK;
}

static int register_ota_routes(httpd_handle_t server)
{
    httpd_uri_t uri_ota = {
        .uri      = NULL,
        .method   = HTTP_POST,
        .handler  = ota_handler,
        .user_ctx = NULL,
    };

    uri_ota.uri = "/ota/firmware";
    uri_ota.user_ctx = (void *)OTA_TYPE_FIRMWARE;
    httpd_register_uri_handler(server, &uri_ota);
    uri_ota.uri = "/ota/configuration";
    uri_ota.user_ctx = (void *)OTA_TYPE_CONFIG;
    httpd_register_uri_handler(server, &uri_ota);

    return 0;
}

static void fs_add_directory_to_response(cJSON *response, const char *name)
{
    int i, size = cJSON_GetArraySize(response);
    cJSON *object;

    for (i = 0; i < size; i++)
    {
        cJSON *entry = cJSON_GetArrayItem(response, i);
        if (!strcmp(cJSON_GetObjectItem(entry, "name")->valuestring, name) &&
            !strcmp(cJSON_GetObjectItem(entry, "type")->valuestring,
            "directory"))
        {
            return;
        }
    }

    ESP_LOGD(TAG, "Adding directory %s", name);
    object = cJSON_CreateObject();
    cJSON_AddStringToObject(object, "type", "directory");
    cJSON_AddStringToObject(object, "name", name);
    cJSON_AddItemToArray(response, object);
}

static void fs_add_file_to_response(cJSON *response, const char *full_name,
    const char *name)
{
    char full_path[PATH_MAX];
    struct stat st;
    cJSON *object;

    snprintf(full_path, sizeof(full_path), "/spiffs/%s", full_name);
    if (stat(full_path, &st))
        return;

    ESP_LOGD(TAG, "Adding file %s", name);
    object = cJSON_CreateObject();
    cJSON_AddStringToObject(object, "type", "file");
    cJSON_AddStringToObject(object, "name", name);
    cJSON_AddNumberToObject(object, "size", st.st_size);
    cJSON_AddItemToArray(response, object);
}

static esp_err_t fs_serve_directory(httpd_req_t *req, const char *path)
{
    DIR *dir;
    struct dirent *entry;
    esp_err_t ret;
    cJSON *response;
    char *response_str;
    size_t path_len = strlen(path);

    ESP_LOGD(TAG, "Serving file list of: %s", path );

    if (!(dir = opendir("/spiffs")))
        return httpd_resp_send_500(req);

    response = cJSON_CreateArray();
    while((entry = readdir(dir)))
    {
        char *slash_location, *relative_name;

        ESP_LOGD(TAG, "Found entry %s", entry->d_name);

        /* Check if path is under this directory */
        if (strncmp(path + 1, entry->d_name, path_len - 1))
            continue;

        relative_name = strdup(entry->d_name + path_len - 1);

        if ((slash_location = strchr(relative_name, '/')))
        {
            *slash_location = '\0';
            fs_add_directory_to_response(response, relative_name);
        }
        else
            fs_add_file_to_response(response, entry->d_name, relative_name);

        free(relative_name);
    }
    closedir(dir);

    if (!cJSON_GetArraySize(response))
    {
        cJSON_Delete(response);
        return httpd_resp_send_404(req);
    }

    response_str = cJSON_PrintUnformatted(response);
    httpd_resp_set_type(req, "application/json");
    ret = httpd_resp_sendstr(req, response_str);

    cJSON_free(response_str);
    cJSON_Delete(response);
    return ret;
}

static esp_err_t fs_serve_file(httpd_req_t *req, const char *path)
{
    char full_path[PATH_MAX], buffer[2048];
    struct stat st;
    int fd, len;

    snprintf(full_path, sizeof(full_path), "/spiffs%s", path);
    ESP_LOGD(TAG, "Serving file %s", full_path);

    if (stat(full_path, &st))
        return httpd_resp_send_404(req);

    if ((fd = open(full_path, O_RDONLY)) < 0)
        return httpd_resp_send_500(req);

    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_send(req, NULL, st.st_size);
    while ((len = read(fd, buffer, sizeof(buffer))) > 0)
        httpd_send(req, buffer, len);

    close(fd);
    return len < 0 ? ESP_FAIL : ESP_OK;
}

static esp_err_t fs_get_handler(httpd_req_t *req)
{
    const char *path = req->uri + strlen("/fs");

    ESP_LOGD(TAG, "Handling GET for: '%s'", path);

    if (path[strlen(path) - 1] == '/')
        return fs_serve_directory(req, path);
    return fs_serve_file(req, path);
}

static esp_err_t fs_post_handler(httpd_req_t *req)
{
    const char *path = req->uri + strlen("/fs");
    char full_path[PATH_MAX], buffer[2048];
    int fd, ret = 0;
    size_t total_received = 0;

    ESP_LOGD(TAG, "Handling POST for: '%s'", path);

    if (path[strlen(path) - 1] == '/')
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);

    ret = snprintf(full_path, sizeof(full_path), "/spiffs%s", path);
    if (ret < 0 || ret > sizeof(full_path))
    {
        ESP_LOGE(TAG, "Requested path is too long");
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);
    }

    if ((fd = open(full_path, O_WRONLY | O_TRUNC | O_CREAT)) < 0)
    {
        ESP_LOGE(TAG, "Failed opening file: %d (%s)", errno, strerror(errno));
        return httpd_resp_send_500(req);
    }

    while (req->content_len - total_received > 0)
    {
        if ((ret = upload_recv(req, buffer, 2048)) <= 0)
            break;
        total_received += ret;
        if ((ret = write(fd, buffer, ret)) < 0)
        {
            ESP_LOGE(TAG, "Failed writing to file: %d (%s)", errno,
                strerror(errno));
            break;
        }
        ESP_LOGD(TAG, "Wrote %d bytes (%zu/%zu)", ret, total_received,
            req->content_len);
    }
    close(fd);

    if (ret < 0 || total_received != req->content_len)
    {
        ESP_LOGE(TAG, "Failed downloading file: %d (%s)", errno,
            strerror(errno));
        unlink(full_path);
        return httpd_resp_send_500(req);
    }

    return httpd_resp_sendstr(req, "OK");
}

static esp_err_t fs_delete_handler(httpd_req_t *req)
{
    const char *path = req->uri + strlen("/fs");
    char full_path[PATH_MAX];

    ESP_LOGD(TAG, "Handling DELETE for: '%s'", path);

    snprintf(full_path, sizeof(full_path), "/spiffs%s", path);
    if (unlink(full_path))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, NULL);

    return httpd_resp_sendstr(req, "OK");
}

static int register_fs_routes(httpd_handle_t server)
{
    httpd_uri_t uri_fs = {
        .uri      = "/fs/*",
        .method   = HTTP_GET,
        .handler  = NULL,
        .user_ctx = NULL,
    };

    uri_fs.method = HTTP_GET;
    uri_fs.handler = fs_get_handler;
    httpd_register_uri_handler(server, &uri_fs);

    uri_fs.method = HTTP_POST;
    uri_fs.handler = fs_post_handler;
    httpd_register_uri_handler(server, &uri_fs);

    uri_fs.method = HTTP_DELETE;
    uri_fs.handler = fs_delete_handler;
    httpd_register_uri_handler(server, &uri_fs);

    return 0;
}

static const char *content_type_get(const char *path)
{
    static const struct {
        const char *ext;
        const char *type;
    } *p, types[] = {
        { ".css", "text/css" },
        { ".js", "application/javascript" },
        { ".json", "application/json" },
        { ".svg", "image/svg+xml" },
        { ".png", "image/png" },
        { ".ico", "image/x-icon" },
        { NULL, "text/html" },
    };
    const char *ext = strrchr(path, '.');

    for (p = types; p->ext; p++)
    {
        if (ext && !strcmp(ext, p->ext))
            break;
    }

    return p->type;
}

static esp_err_t static_file_handler(httpd_req_t *req)
{
    httpd_static_file *static_file = (httpd_static_file *)req->user_ctx;

    ESP_LOGD(TAG, "Handling route for %s", static_file->path);
    /* Browsers ignore stylesheets/scripts served with the wrong type in
     * standards mode */
    httpd_resp_set_type(req, content_type_get(static_file->path));
    httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    return httpd_resp_send(req, (const char *)static_file->start,
        static_file->end - static_file->start);
}

static int register_static_routes(httpd_handle_t server)
{
    httpd_static_file *static_file;
    httpd_uri_t uri_static_file = {
        .uri      = NULL,
        .method   = HTTP_GET,
        .handler  = static_file_handler,
        .user_ctx = NULL,
    };

    for (static_file = httpd_static_files; static_file->path; static_file++)
    {
        ESP_LOGD(TAG, "Registerting route %s", static_file->path);
        uri_static_file.uri = static_file->path;
        uri_static_file.user_ctx = static_file;
        httpd_register_uri_handler(server, &uri_static_file);
    }

    return 0;
}

int httpd_initialize(void)
{
    ESP_LOGI(TAG, "Initializing HTTP server");

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;

    config.max_uri_handlers = 20;
    config.stack_size = 8192;
    config.lru_purge_enable = 1;
    ESP_ERROR_CHECK(httpd_start(&server, &config));

    /* Register URI handlers */
    register_management_routes(server);
    register_camera_routes(server);
    register_ota_routes(server);
    register_fs_routes(server);
    register_static_routes(server);

    return 0;
}
