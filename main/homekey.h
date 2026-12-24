#ifndef HOMEKEY_H
#define HOMEKEY_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Values match HomeKit's Lock Current/Target State characteristics */
typedef enum {
    HOMEKEY_LOCK_STATE_UNSECURED = 0,
    HOMEKEY_LOCK_STATE_SECURED = 1,
    HOMEKEY_LOCK_STATE_JAMMED = 2,
    HOMEKEY_LOCK_STATE_UNKNOWN = 3,
} homekey_lock_state_t;

/* Event callback types */
typedef void (*homekey_on_tap_cb_t)(const uint8_t *issuer_id,
    size_t issuer_id_len, const uint8_t *endpoint_id, size_t endpoint_id_len);
/* The issuer ID is that of the requesting controller, NULL if unknown */
typedef void (*homekey_on_target_state_cb_t)(homekey_lock_state_t target,
    const uint8_t *issuer_id, size_t issuer_id_len);

/* Event handlers */
/* A HomeKey was successfully authenticated */
void homekey_set_on_tap_cb(homekey_on_tap_cb_t cb);
/* A HomeKit controller (Home app, Siri, ...) requested to lock/unlock */
void homekey_set_on_target_state_cb(homekey_on_target_state_cb_t cb);

/* Update the lock state exposed to HomeKit, i.e. the state of the real lock */
void homekey_lock_state_set(homekey_lock_state_t current,
    homekey_lock_state_t target);

int homekey_initialize(const char *name, const char *serial_number,
    const char *setup_code, const char *setup_id, const char *hardware_finish,
    int sck, int miso, int mosi, int cs);

#ifdef __cplusplus
}
#endif

#endif
