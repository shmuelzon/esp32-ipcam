/* Used instead of homekey.cpp when CONFIG_IPCAM_HOMEKEY is disabled, so the
 * HomeKit/HomeKey stack isn't linked in at all */
#include "homekey.h"
#include <esp_log.h>

static const char *TAG = "HomeKey";

void homekey_set_on_tap_cb(homekey_on_tap_cb_t cb)
{
}

void homekey_set_on_target_state_cb(homekey_on_target_state_cb_t cb)
{
}

void homekey_lock_state_set(homekey_lock_state_t current,
    homekey_lock_state_t target)
{
}

int homekey_initialize(const char *name, const char *serial_number,
    const char *setup_code, const char *setup_id, const char *hardware_finish,
    int sck, int miso, int mosi, int cs)
{
    ESP_LOGW(TAG, "HomeKey configured but not supported by this build");

    return 0;
}
