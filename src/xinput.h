#ifndef PAD_XINPUT_H
#define PAD_XINPUT_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool mounted;          // the console enumerated the controller
    bool suspended;        // USB bus suspended by the host
    bool authenticated;    // XSM3 challenge/verify completed since the last mount
    uint32_t auth_count;   // completed XSM3 handshakes since boot
    uint8_t led;           // last LED pattern the console sent (0x06-0x09 = player 1-4)
    uint8_t rumble_l, rumble_r;  // current motor levels: left = large/low-frequency, right = small
    uint32_t rumble_count; // rumble changes since boot (= id of the last event)
    uint32_t wake_count;   // wake signals sent since boot
    uint32_t mount_count;
} xinput_status_t;

// Player number 1-4 from the console's LED pattern, 0 when unknown (none yet, blinking all...).
int xinput_player(void);

// One change of the motor levels sent by the console.
typedef struct {
    uint32_t id;       // 1, 2, 3... since boot
    uint32_t t_ms;     // ms since the Pico booted
    uint8_t left, right;
} rumble_event_t;

// Copies the buffered events with id > since (oldest first, at most max) into out;
// returns how many. *lost = true when events after `since` were already overwritten.
int xinput_rumble_events(uint32_t since, rumble_event_t *out, int max, bool *lost);

void xinput_init(void);
void xinput_task(void);
const xinput_status_t *xinput_status(void);

// Drives the D+/D- wake state a genuine wired controller sends to a 360 in standby.
// Returns false (and sends nothing) when the console is already on.
bool xinput_wake(void);

#endif
