#include "homekey.h"
#include <HK_HomeKit.h>
#include <ddk/homekey/ProfileFactory.h>
#include <ddk/session/Session.h>
#include <ddk/store/CredentialStore.h>
#include <ddk/store/Issuer.h>
#include <ddk/store/ReaderIdentity.h>
#include <ddk/transport/NfcChannel.h>
#include <pn532_cxx/pn532.hpp>
#include <pn532_hal/spi.hpp>
#include <hap.h>
#include <hap_apple_chars.h>
#include <hap_apple_servs.h>
#include <cJSON.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <mbedtls/sha256.h>
#include <nvs.h>
#include <algorithm>
#include <array>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

/* HomeKey support: a HomeKit Lock accessory with an NFC Access service, plus a
 * PN532 reader authenticating Apple Wallet home keys. The accessory doesn't
 * actuate anything. Taps and HomeKit lock/unlock requests are reported via
 * callbacks, and the real lock's state is fed back with
 * homekey_lock_state_set() */

static const char *TAG = "HomeKey";
static const char *nvs_namespace = "homekey";
static const char *nvs_key = "data";

/* Callback functions */
static homekey_on_tap_cb_t on_tap_cb = NULL;
static homekey_on_target_state_cb_t on_target_state_cb = NULL;

/* Serializes access to the credential store between the HAP and NFC tasks */
static std::mutex store_mutex;

/* Utilities */
static std::string to_hex(const std::vector<uint8_t> &data)
{
    static const char digits[] = "0123456789ABCDEF";
    std::string s;

    s.reserve(data.size() * 2);
    for (uint8_t b : data)
    {
        s.push_back(digits[b >> 4]);
        s.push_back(digits[b & 0xf]);
    }

    return s;
}

static std::vector<uint8_t> from_hex(const char *s)
{
    std::vector<uint8_t> data;

    for (; s && s[0] && s[1]; s += 2)
    {
        char byte[3] = { s[0], s[1], '\0' };
        data.push_back(strtoul(byte, NULL, 16));
    }

    return data;
}

/* The issuer ID is the first 8 bytes of SHA256("key-identifier" || LTPK) */
static std::vector<uint8_t> issuer_id_from_ltpk(const uint8_t *ltpk, size_t len)
{
    static const char prefix[] = "key-identifier";
    mbedtls_sha256_context ctx;
    uint8_t hash[32];

    mbedtls_sha256_init(&ctx);
    mbedtls_sha256_starts(&ctx, 0);
    mbedtls_sha256_update(&ctx, (const uint8_t *)prefix, sizeof(prefix) - 1);
    mbedtls_sha256_update(&ctx, ltpk, len);
    mbedtls_sha256_finish(&ctx, hash);
    mbedtls_sha256_free(&ctx);

    return std::vector<uint8_t>(hash, hash + 8);
}

/* ISO/IEC 14443-3 Type A CRC */
static void crc16a(const uint8_t *data, size_t len, uint8_t *result)
{
    uint16_t crc = 0x6363;
    size_t i;

    for (i = 0; i < len; i++)
    {
        uint8_t b = data[i] ^ (crc & 0xff);
        b ^= b << 4;
        crc = (crc >> 8) ^ (b << 8) ^ (b << 3) ^ (b >> 4);
    }

    result[0] = crc & 0xff;
    result[1] = crc >> 8;
}

/* Credential store, persisted as JSON in NVS */
class NvsCredentialStore : public ddk::CredentialStore {
public:
    const ddk::ReaderIdentity &reader_identity() const override
    {
        return identity_;
    }

    void provision_identity(const ddk::ReaderIdentity &identity) override
    {
        identity_ = identity;
    }

    ddk::span<ddk::Issuer> issuers() override
    {
        return ddk::span<ddk::Issuer>(issuers_.data(), issuers_.size());
    }

    void save() override;
    void load();
    void clear();

    bool provisioned() const
    {
        return identity_.group_identifier.size() == 8 &&
            !identity_.private_key.empty();
    }

    void issuer_add(const std::string &ctrl_id, const uint8_t *ltpk, size_t len);
    void issuer_remove(const std::string &ctrl_id);

private:
    ddk::ReaderIdentity identity_;
    std::vector<ddk::Issuer> issuers_;
    /* HAP controller ID to issuer ID, needed as controllers are already gone
     * when we're notified they were removed */
    std::map<std::string, std::vector<uint8_t>> controllers_;
};

static NvsCredentialStore store;

void NvsCredentialStore::save()
{
    cJSON *root = cJSON_CreateObject(), *reader, *issuers, *controllers;
    nvs_handle_t nvs;
    char *json;

    reader = cJSON_AddObjectToObject(root, "reader");
    cJSON_AddStringToObject(reader, "sk", to_hex(identity_.private_key).c_str());
    cJSON_AddStringToObject(reader, "pk", to_hex(identity_.public_key).c_str());
    cJSON_AddStringToObject(reader, "pkx", to_hex(identity_.public_key_x).c_str());
    cJSON_AddStringToObject(reader, "gid", to_hex(identity_.group_identifier).c_str());
    cJSON_AddStringToObject(reader, "sub", to_hex(identity_.sub_identifier).c_str());

    issuers = cJSON_AddArrayToObject(root, "issuers");
    for (const auto &issuer : issuers_)
    {
        cJSON *i = cJSON_CreateObject();
        cJSON *endpoints = cJSON_AddArrayToObject(i, "endpoints");

        cJSON_AddStringToObject(i, "id", to_hex(issuer.id).c_str());
        cJSON_AddStringToObject(i, "pk", to_hex(issuer.public_key).c_str());
        cJSON_AddStringToObject(i, "pkx", to_hex(issuer.public_key_x).c_str());
        for (const auto &endpoint : issuer.endpoints)
        {
            cJSON *e = cJSON_CreateObject();

            cJSON_AddStringToObject(e, "id", to_hex(endpoint.id).c_str());
            cJSON_AddStringToObject(e, "pk", to_hex(endpoint.public_key).c_str());
            cJSON_AddStringToObject(e, "pkx", to_hex(endpoint.public_key_x).c_str());
            cJSON_AddStringToObject(e, "persistent",
                to_hex(endpoint.persistent_key).c_str());
            cJSON_AddNumberToObject(e, "used_at", endpoint.used_at);
            cJSON_AddNumberToObject(e, "counter", endpoint.counter);
            cJSON_AddNumberToObject(e, "key_type", (int)endpoint.key_type);
            cJSON_AddItemToArray(endpoints, e);
        }
        cJSON_AddItemToArray(issuers, i);
    }

    controllers = cJSON_AddObjectToObject(root, "controllers");
    for (const auto &c : controllers_)
        cJSON_AddStringToObject(controllers, c.first.c_str(), to_hex(c.second).c_str());

    json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);

    if (nvs_open(nvs_namespace, NVS_READWRITE, &nvs) == ESP_OK)
    {
        if (nvs_set_str(nvs, nvs_key, json) != ESP_OK || nvs_commit(nvs) != ESP_OK)
            ESP_LOGE(TAG, "Failed saving credentials");
        nvs_close(nvs);
    }
    cJSON_free(json);
}

void NvsCredentialStore::load()
{
    cJSON *root, *reader, *item, *controller;
    nvs_handle_t nvs;
    size_t len = 0;
    char *json;

    if (nvs_open(nvs_namespace, NVS_READONLY, &nvs) != ESP_OK)
        return;

    if (nvs_get_str(nvs, nvs_key, NULL, &len) != ESP_OK || !len)
    {
        nvs_close(nvs);
        return;
    }

    json = (char *)malloc(len);
    nvs_get_str(nvs, nvs_key, json, &len);
    nvs_close(nvs);
    root = cJSON_Parse(json);
    free(json);
    if (!root)
    {
        ESP_LOGE(TAG, "Failed parsing stored credentials");
        return;
    }

#define HEX(obj, name) \
    from_hex(cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(obj, name)))
#define NUM(obj, name) \
    cJSON_GetNumberValue(cJSON_GetObjectItemCaseSensitive(obj, name))

    reader = cJSON_GetObjectItemCaseSensitive(root, "reader");
    identity_.private_key = HEX(reader, "sk");
    identity_.public_key = HEX(reader, "pk");
    identity_.public_key_x = HEX(reader, "pkx");
    identity_.group_identifier = HEX(reader, "gid");
    identity_.sub_identifier = HEX(reader, "sub");

    issuers_.clear();
    cJSON_ArrayForEach(item, cJSON_GetObjectItemCaseSensitive(root, "issuers"))
    {
        ddk::Issuer issuer;
        cJSON *e;

        issuer.id = HEX(item, "id");
        issuer.public_key = HEX(item, "pk");
        issuer.public_key_x = HEX(item, "pkx");
        cJSON_ArrayForEach(e, cJSON_GetObjectItemCaseSensitive(item, "endpoints"))
        {
            ddk::Endpoint endpoint;

            endpoint.id = HEX(e, "id");
            endpoint.public_key = HEX(e, "pk");
            endpoint.public_key_x = HEX(e, "pkx");
            endpoint.persistent_key = HEX(e, "persistent");
            endpoint.used_at = NUM(e, "used_at");
            endpoint.counter = NUM(e, "counter");
            endpoint.key_type = (ddk::KeyType)(int)NUM(e, "key_type");
            issuer.endpoints.push_back(endpoint);
        }
        issuers_.push_back(issuer);
    }

    controllers_.clear();
    cJSON_ArrayForEach(controller, cJSON_GetObjectItemCaseSensitive(root, "controllers"))
        controllers_[controller->string] = from_hex(controller->valuestring);

#undef HEX
#undef NUM

    cJSON_Delete(root);
    ESP_LOGI(TAG, "Loaded %u issuer(s), reader %sprovisioned", issuers_.size(),
        provisioned() ? "" : "not ");
}

void NvsCredentialStore::clear()
{
    identity_ = ddk::ReaderIdentity();
    issuers_.clear();
    controllers_.clear();
    save();
}

void NvsCredentialStore::issuer_add(const std::string &ctrl_id,
    const uint8_t *ltpk, size_t len)
{
    std::vector<uint8_t> id = issuer_id_from_ltpk(ltpk, len);

    controllers_[ctrl_id] = id;
    if (std::none_of(issuers_.begin(), issuers_.end(),
        [&id](const ddk::Issuer &issuer) { return issuer.id == id; }))
    {
        ddk::Issuer issuer;

        issuer.id = id;
        issuer.public_key.assign(ltpk, ltpk + len);
        issuers_.push_back(issuer);
        ESP_LOGI(TAG, "Added issuer %s", to_hex(id).c_str());
    }
    save();
}

void NvsCredentialStore::issuer_remove(const std::string &ctrl_id)
{
    auto it = controllers_.find(ctrl_id);
    std::vector<uint8_t> id;

    if (it == controllers_.end())
        return;

    id = it->second;
    controllers_.erase(it);
    for (auto i = issuers_.begin(); i != issuers_.end(); i++)
    {
        if (i->id == id)
        {
            ESP_LOGI(TAG, "Removed issuer %s", to_hex(id).c_str());
            issuers_.erase(i);
            break;
        }
    }
    save();
}

/* HomeKit */
static hap_char_t *lock_current_state_char, *lock_target_state_char;
static hap_char_t *nfc_control_point_char;
/* HAP keeps pointers to TLV8 values, so these must outlive the characteristics */
static std::vector<uint8_t> nfc_control_point_response;
static uint8_t nfc_supported_conf[] = {
    0x01, 0x01, 0x10, /* Maximum number of issuer keys */
    0x02, 0x01, 0x10, /* Maximum number of suspended device credential keys */
};
static uint8_t empty_tlv[] = { 0 };
static const std::map<std::string, std::array<uint8_t, 6>> hardware_finishes = {
    { "tan", { 0x01, 0x04, 0xce, 0xd5, 0xda, 0x00 } },
    { "gold", { 0x01, 0x04, 0xaa, 0xd6, 0xec, 0x00 } },
    { "silver", { 0x01, 0x04, 0xe3, 0xe3, 0xe3, 0x00 } },
    { "black", { 0x01, 0x04, 0x00, 0x00, 0x00, 0x00 } },
};
static std::array<uint8_t, 6> hardware_finish;

static int lock_mechanism_write(hap_write_data_t write_data[], int count,
    void *serv_priv, void *write_priv)
{

    char *ctrl_id = hap_req_get_ctrl_id(write_priv);
    hap_ctrl_data_t *ctrl = ctrl_id ? hap_get_controller_data(ctrl_id) : NULL;
    std::vector<uint8_t> issuer_id;
    int i;

    /* Identify the requester the same way HomeKey identifies issuers */
    if (ctrl)
        issuer_id = issuer_id_from_ltpk(ctrl->info.ltpk, sizeof(ctrl->info.ltpk));

    for (i = 0; i < count; i++)
    {
        hap_write_data_t *write = &write_data[i];

        if (strcmp(hap_char_get_type_uuid(write->hc),
            HAP_CHAR_UUID_LOCK_TARGET_STATE))
        {
            *(write->status) = HAP_STATUS_RES_ABSENT;
            continue;
        }

        /* Only reflect the request, the current state is updated once the
         * real lock reports its new state */
        ESP_LOGI(TAG, "HomeKit controller %s (issuer %s) requested to %s",
            ctrl_id ? : "unknown", to_hex(issuer_id).c_str(),
            write->val.u ? "lock" : "unlock");
        hap_char_update_val(write->hc, &write->val);
        *(write->status) = HAP_STATUS_SUCCESS;
        if (on_target_state_cb)
        {
            on_target_state_cb((homekey_lock_state_t)write->val.u,
                issuer_id.empty() ? NULL : issuer_id.data(), issuer_id.size());
        }
    }

    return HAP_SUCCESS;
}

static int lock_management_write(hap_write_data_t write_data[], int count,
    void *serv_priv, void *write_priv)
{
    int i;

    /* Lock control point commands aren't supported, just acknowledge them */
    for (i = 0; i < count; i++)
        *(write_data[i].status) = HAP_STATUS_SUCCESS;

    return HAP_SUCCESS;
}

static int nfc_access_write(hap_write_data_t write_data[], int count,
    void *serv_priv, void *write_priv)
{
    int i;

    for (i = 0; i < count; i++)
    {
        hap_write_data_t *write = &write_data[i];
        hap_val_t val;

        if (strcmp(hap_char_get_type_uuid(write->hc),
            HAP_CHAR_UUID_NFC_ACCESS_CONTROL_POINT))
        {
            *(write->status) = HAP_STATUS_RES_ABSENT;
            continue;
        }

        std::vector<uint8_t> request(write->val.t.buf,
            write->val.t.buf + write->val.t.buflen);
        {
            std::lock_guard<std::mutex> lock(store_mutex);
            HK_HomeKit ctx(store, []() {
                ESP_LOGI(TAG, "Reader key removed");
                store.clear();
            }, request);
            nfc_control_point_response = ctx.processResult();
        }

        /* The response is returned as the write response value. An empty
         * vector's data() may be NULL, which HAP would send as null instead
         * of an empty TLV, e.g., when asked for a reader key we don't have */
        val.t.buf = nfc_control_point_response.empty() ? empty_tlv :
            nfc_control_point_response.data();
        val.t.buflen = nfc_control_point_response.size();
        hap_char_update_val(write->hc, &val);
        *(write->status) = HAP_STATUS_SUCCESS;
    }

    return HAP_SUCCESS;
}

static void hap_event_handler(hap_event_t event, void *data)
{
    hap_ctrl_data_t *ctrl;

    switch (event)
    {
    case HAP_EVENT_CTRL_PAIRED:
        if (!(ctrl = hap_get_controller_data((char *)data)))
            break;
        ESP_LOGI(TAG, "Controller %s paired", (char *)data);
        {
            std::lock_guard<std::mutex> lock(store_mutex);
            store.issuer_add((char *)data, ctrl->info.ltpk,
                sizeof(ctrl->info.ltpk));
        }
        break;
    case HAP_EVENT_CTRL_UNPAIRED:
        ESP_LOGI(TAG, "Controller %s unpaired", (char *)data);
        {
            std::lock_guard<std::mutex> lock(store_mutex);
            /* Last controller removed, accessory was reset */
            if (hap_get_paired_controller_count() == 0)
                store.clear();
            else
                store.issuer_remove((char *)data);
        }
        break;
    default:
        break;
    }
}

static int accessory_identify(hap_acc_t *ha)
{
    ESP_LOGI(TAG, "Accessory identified");
    return HAP_SUCCESS;
}

static int homekit_initialize(const char *name, const char *serial_number,
    const char *setup_code, const char *setup_id)
{
    static uint8_t product_data[] = { 'I', 'P', 'C', 'A', 'M', 'H', 'K', '1' };
    hap_tlv8_val_t hw_finish = { hardware_finish.data(), hardware_finish.size() };
    hap_tlv8_val_t empty = { empty_tlv, 0 };
    hap_tlv8_val_t supported_conf = { nfc_supported_conf,
        sizeof(nfc_supported_conf) };
    hap_acc_cfg_t cfg = {};
    hap_cfg_t hap_cfg;
    hap_acc_t *accessory;
    hap_serv_t *serv;

    hap_init(HAP_TRANSPORT_WIFI);
    hap_get_config(&hap_cfg);
    hap_cfg.task_stack_size = 6144;
    hap_set_config(&hap_cfg);

    cfg.name = strdup(name);
    cfg.manufacturer = (char *)"ESP32-IPCAM";
    cfg.model = (char *)"IPCAM";
    cfg.serial_num = strdup(serial_number);
    cfg.fw_rev = (char *)"1.0.0";
    cfg.hw_finish = &hw_finish;
    cfg.pv = (char *)"1.1.0";
    cfg.cid = HAP_CID_LOCK;
    cfg.identify_routine = accessory_identify;

    if (!(accessory = hap_acc_create(&cfg)))
    {
        ESP_LOGE(TAG, "Failed creating accessory");
        return -1;
    }
    hap_acc_add_product_data(accessory, product_data, sizeof(product_data));
    hap_acc_add_wifi_transport_service(accessory, 0);

    /* Lock mechanism, state is unknown until we're told otherwise */
    serv = hap_serv_lock_mechanism_create(HOMEKEY_LOCK_STATE_UNKNOWN,
        HOMEKEY_LOCK_STATE_SECURED);
    hap_serv_set_write_cb(serv, lock_mechanism_write);
    hap_acc_add_serv(accessory, serv);
    lock_current_state_char = hap_serv_get_char_by_uuid(serv,
        HAP_CHAR_UUID_LOCK_CURRENT_STATE);
    lock_target_state_char = hap_serv_get_char_by_uuid(serv,
        HAP_CHAR_UUID_LOCK_TARGET_STATE);

    serv = hap_serv_lock_management_create(&empty, (char *)"1.0");
    hap_serv_set_write_cb(serv, lock_management_write);
    hap_acc_add_serv(accessory, serv);

    serv = hap_serv_nfc_access_create(0, &empty, &supported_conf);
    hap_serv_set_write_cb(serv, nfc_access_write);
    hap_acc_add_serv(accessory, serv);
    nfc_control_point_char = hap_serv_get_char_by_uuid(serv,
        HAP_CHAR_UUID_NFC_ACCESS_CONTROL_POINT);

    hap_add_accessory(accessory);
    hap_set_setup_code(setup_code);
    hap_set_setup_id(setup_id);
    hap_register_event_handler(hap_event_handler);

    if (hap_start() != HAP_SUCCESS)
    {
        ESP_LOGE(TAG, "Failed starting HomeKit");
        return -1;
    }

    ESP_LOGI(TAG, "HomeKit started, %d controller(s) paired",
        hap_get_paired_controller_count());

    return 0;
}

/* NFC */
static const uint32_t nfc_retry_interval_ms = 10000;
static const uint32_t nfc_check_interval_ms = 5000;
static const uint8_t ecp_header[] = { 0x6a, 0x02, 0xcb, 0x02, 0x06, 0x02, 0x11, 0x00 };
static const uint8_t select_homekey_applet[] = {
    0x00, 0xa4, 0x04, 0x00, 0x07, 0xa0, 0x00, 0x00, 0x08, 0x58, 0x01, 0x01, 0x00,
};

typedef struct {
    int sck, miso, mosi, cs;
} nfc_pins_t;

static bool nfc_exchange_apdu(pn532::Frontend &nfc,
    const std::vector<uint8_t> &send, std::vector<uint8_t> &recv)
{
    if (send.size() > 255)
        return false;

    recv.clear();
    if (nfc.InDataExchange(pn532::span<const uint8_t>(send.data(), send.size()),
        recv, 1000) != pn532::Status::SUCCESS)
    {
        return false;
    }

    /* Strip the PN532 status bytes */
    if (recv.size() >= 2)
        recv.erase(recv.begin(), recv.begin() + 2);

    return true;
}

static bool nfc_configure(pn532::Frontend &nfc, uint32_t *version)
{
    std::optional<uint32_t> v;

    if (nfc.begin() != pn532::Status::SUCCESS ||
        !(v = nfc.GetFirmwareVersion()))
    {
        return false;
    }

    *version = *v;

    /* RF field on, no retries, timings and maximum retries as HomeKey needs */
    return nfc.RFConfiguration(0x01, { 0x03 }) == pn532::Status::SUCCESS &&
        nfc.setPassiveActivationRetries(0) == pn532::Status::SUCCESS &&
        nfc.RFConfiguration(0x02, { 0x00, 0x0b, 0x10 }) == pn532::Status::SUCCESS &&
        nfc.RFConfiguration(0x04, { 0xff }) == pn532::Status::SUCCESS;
}

static void nfc_wait_configured(pn532::Frontend &nfc)
{
    uint32_t version;
    bool warned = false;

    while (!nfc_configure(nfc, &version))
    {
        if (!warned)
            ESP_LOGW(TAG, "PN532 not found, will keep trying");
        warned = true;
        vTaskDelay(pdMS_TO_TICKS(nfc_retry_interval_ms));
    }

    ESP_LOGI(TAG, "Found PN532, firmware %lu.%lu", (version >> 24) & 0xff,
        (version >> 16) & 0xff);
}

static void nfc_authenticate(pn532::Frontend &nfc,
    const std::vector<uint8_t> &select_response)
{
    auto channel = std::make_shared<ddk::NfcChannel>(
        [&nfc](std::vector<uint8_t> &send, std::vector<uint8_t> &recv) {
            return nfc_exchange_apdu(nfc, send, recv);
        });
    std::lock_guard<std::mutex> lock(store_mutex);
    ddk::Session session(channel, store);
    auto profile = ddk::homekey::make_profile();
    ddk::FlowState state = ddk::FlowState::Selected;
    ddk::AuthOutcome outcome;

    if (profile->validate_select(session, select_response) !=
        ddk::FailureReason::None)
    {
        ESP_LOGW(TAG, "HomeKey rejected SELECT response");
        return;
    }

    while (state != ddk::FlowState::Done && state != ddk::FlowState::Failed)
        state = profile->step(session, state);

    if (!(outcome = profile->finalize(session)))
    {
        ESP_LOGW(TAG, "HomeKey authentication failed");
        profile->control_flow(session, 0x00, 0x00);
        return;
    }

    profile->control_flow(session, 0x01, 0x00);
    ESP_LOGI(TAG, "HomeKey authenticated, issuer %s, endpoint %s",
        to_hex(outcome.issuer->id).c_str(), to_hex(outcome.endpoint->id).c_str());
    if (on_tap_cb)
    {
        on_tap_cb(outcome.issuer->id.data(), outcome.issuer->id.size(),
            outcome.endpoint->id.data(), outcome.endpoint->id.size());
    }
}

static void nfc_task(void *pvParameter)
{
    nfc_pins_t *pins = (nfc_pins_t *)pvParameter;
    pn532::SpiTransport transport(GPIO_NUM_NC, (gpio_num_t)pins->miso,
        (gpio_num_t)pins->mosi, (gpio_num_t)pins->sck, (gpio_num_t)pins->cs);
    pn532::Frontend nfc(transport);
    std::array<uint8_t, 18> ecp;
    std::vector<uint8_t> uid, response;
    std::array<uint8_t, 2> atqa;
    uint8_t sak;
    TickType_t last_check;

    nfc_wait_configured(nfc);
    last_check = xTaskGetTickCount();

    while (1)
    {
        /* The PN532 loses its configuration if it resets, e.g., on a power
         * dip, while still answering commands. Reapply it periodically, it's
         * only a few short commands */
        if (xTaskGetTickCount() - last_check >= pdMS_TO_TICKS(nfc_check_interval_ms))
        {
            uint32_t version;

            if (!nfc_configure(nfc, &version))
            {
                ESP_LOGW(TAG, "PN532 stopped responding");
                nfc_wait_configured(nfc);
            }
            last_check = xTaskGetTickCount();
        }

        /* Express mode: advertise our reader group so iPhones/Watches respond
         * without authentication */
        if (store.provisioned())
        {
            std::copy(std::begin(ecp_header), std::end(ecp_header), ecp.begin());
            std::copy(store.reader_identity().group_identifier.begin(),
                store.reader_identity().group_identifier.end(), ecp.begin() + 8);
            crc16a(ecp.data(), 16, ecp.data() + 16);
            /* No tag is expected to answer the ECP frame itself */
            (void)nfc.InCommunicateThru(pn532::span<const uint8_t>(ecp.data(),
                ecp.size()), response, 50);
        }

        uid.clear();
        if (nfc.InListPassiveTarget(0x00, uid, atqa, sak, 500) ==
            pn532::Status::SUCCESS)
        {
            std::vector<uint8_t> select(std::begin(select_homekey_applet),
                std::end(select_homekey_applet));

            if (nfc_exchange_apdu(nfc, select, response) && response.size() >= 2 &&
                response[response.size() - 2] == 0x90 &&
                response[response.size() - 1] == 0x00)
            {
                nfc_authenticate(nfc, response);
            }
            else
                ESP_LOGI(TAG, "Not a HomeKey, UID %s", to_hex(uid).c_str());

            /* Wait for the tag to leave the field */
            do {
                (void)nfc.InRelease(1);
                vTaskDelay(pdMS_TO_TICKS(60));
                uid.clear();
            } while (nfc.InListPassiveTarget(0x00, uid, atqa, sak, 100) ==
                pn532::Status::SUCCESS);
            (void)nfc.InRelease(1);
        }

        vTaskDelay(pdMS_TO_TICKS(100));
    }

    vTaskDelete(NULL);
}

/* API */
extern "C" void homekey_set_on_tap_cb(homekey_on_tap_cb_t cb)
{
    on_tap_cb = cb;
}

extern "C" void homekey_set_on_target_state_cb(homekey_on_target_state_cb_t cb)
{
    on_target_state_cb = cb;
}

extern "C" void homekey_lock_state_set(homekey_lock_state_t current,
    homekey_lock_state_t target)
{
    hap_val_t val;

    if (!lock_current_state_char)
        return;

    val.u = current;
    hap_char_update_val(lock_current_state_char, &val);
    /* Target state only takes secured/unsecured */
    if (target == HOMEKEY_LOCK_STATE_SECURED ||
        target == HOMEKEY_LOCK_STATE_UNSECURED)
    {
        val.u = target;
        hap_char_update_val(lock_target_state_char, &val);
    }
}

extern "C" int homekey_initialize(const char *name, const char *serial_number,
    const char *setup_code, const char *setup_id, const char *finish,
    int sck, int miso, int mosi, int cs)
{
    static nfc_pins_t pins;
    auto it = hardware_finishes.find(finish ? finish : "black");

    ESP_LOGI(TAG, "Initializing HomeKey");

    if (it == hardware_finishes.end())
    {
        ESP_LOGE(TAG, "Unknown hardware finish %s", finish);
        return -1;
    }
    hardware_finish = it->second;

    store.load();

    if (homekit_initialize(name, serial_number, setup_code, setup_id))
        return -1;

    pins = { sck, miso, mosi, cs };
    /* Crypto operations during authentication need quite a bit of stack */
    if (xTaskCreatePinnedToCore(nfc_task, "nfc_task", 8192, &pins, 6, NULL, 0)
        != pdPASS)
    {
        ESP_LOGE(TAG, "Failed creating NFC task");
        return -1;
    }

    return 0;
}
