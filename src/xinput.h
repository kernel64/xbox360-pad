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
    uint8_t rumble_l, rumble_r;
    uint32_t wake_count;   // wake signals sent since boot
    uint32_t mount_count;
} xinput_status_t;

void xinput_init(void);
void xinput_task(void);
const xinput_status_t *xinput_status(void);

// Drives the D+/D- wake state a genuine wired controller sends to a 360 in standby.
// Returns false (and sends nothing) when the console is already on.
bool xinput_wake(void);

#endif
