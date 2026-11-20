#pragma once
// ============================================================
// Fuchey — blelink.h
// "Fuchey Link": the companion app's Bluetooth LE pipe.
//
// One GATT service, two characteristics (like a serial cable):
//   RX  (app writes)   ead10002-af7a-4bd9-943a-231a21b7facb
//   TX  (Fuchey notifies) ead10003-af7a-4bd9-943a-231a21b7facb
//   service            ead10001-af7a-4bd9-943a-231a21b7facb
// Bytes are the same "@@{json}*CRC32\n" lines the USB link uses.
//
// Security (Lock 1 of plans/ble-connection-plan.md):
//  - LE Secure Connections + numeric comparison only (MITM, bonded).
//    Legacy / "Just Works" pairing is refused.
//  - Both characteristics require an encrypted, MITM-authenticated link.
//  - New phones can pair only while the pairing window is open (opened
//    from Fuchey's Bluetooth screen) AND the user accepts the code with
//    the physical B1 button. Outside the window new pairings are refused.
//  - One phone at a time. Unauthenticated links are dropped after 30 s.
//  - Lines go only to the handler set with blelink_set_line_handler();
//    this component never talks to the serial console.
// Untrusted subsystem: must never touch WalletCore.
// ============================================================
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define BLELINK_MAX_LINE 2400  // same cap as UsbProtocol::MAX_LINE_CHARS

typedef enum {
    BLELINK_OFF = 0,        // stack stopped
    BLELINK_ADVERTISING,    // waiting for a phone
    BLELINK_SECURING,       // phone connected, pairing / encrypting
    BLELINK_READY,          // phone connected and authenticated
} blelink_state_t;

// Called from blelink's own task with one complete line (no "\n").
typedef void (*blelink_line_cb_t)(const char *line);

// Start / stop the Bluetooth stack and the Fuchey Link service.
// Not at the same time as the Media Remote (blehid): stop one first.
bool blelink_begin(void);
void blelink_end(void);
bool blelink_is_started(void);
blelink_state_t blelink_state(void);

// Saved on/off choice (NVS namespace "fuchey_ble"). Default: off.
bool blelink_get_enabled(void);
void blelink_set_enabled(bool on);

// Pairing window for NEW phones (already paired phones always work).
void blelink_open_pairing(uint32_t seconds);
void blelink_close_pairing(void);          // also rejects a waiting request
uint32_t blelink_pairing_seconds_left(void);
// A phone is waiting for the user to compare the 6-digit code.
bool blelink_pairing_request(uint32_t *passkey_out);
// User's answer (physical B1 = true, B2 = false).
void blelink_pairing_reply(bool accept);
// Last pairing outcome since it was read: 0 none, 1 paired, 2 failed.
int blelink_take_pair_result(void);

// Paired phones (needs the stack running; -1 when stopped).
int blelink_bond_count(void);
void blelink_forget_all(void);

void blelink_get_name(char *out, size_t out_len);
void blelink_set_line_handler(blelink_line_cb_t cb);

// Send bytes to the connected, authenticated phone (split into
// notifications). Call from a normal task, not a Bluetooth callback.
bool blelink_send(const char *data, size_t len);

#ifdef __cplusplus
}
#endif
