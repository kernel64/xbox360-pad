// Wired Xbox 360 controller (XInput) on the RP2040 USB device port.
//
// Descriptors, the XSM3 control-request flow and the standby wake signal follow
// OGX-Mini 2026 (MIT, https://github.com/MegaCadeDev/OGX-Mini-2026), whose XInput
// descriptors and XSM3 flow come from joypad-os (Apache-2.0,
// https://github.com/joypad-ai/joypad-os). The XSM3 cryptography is libxsm3
// (LGPL-2.1+, https://github.com/InvoxiPlayGames/libxsm3), linked unmodified.

#include "xinput.h"

#include <stdio.h>
#include <string.h>

#include "hardware/structs/usb.h"
#include "hardware/regs/usb.h"
#include "pico/time.h"
#include "pico/unique_id.h"
#include "tusb.h"
#include "device/usbd_pvt.h"

#include "log.h"
#include "pad.h"
#include "xsm3.h"

// Defined (non-static) in libxsm3 xsm3.c but missing from xsm3.h at 7f1b78c.
void xsm3_generate_kv_keys(const uint8_t console_id[0x8]);

#define RHPORT 0
#define EP_SIZE 32

// ---------------------------------------------------------------------------
// Descriptors (genuine wired controller: 045E:028E, bcdDevice 1.14)

static const uint8_t DESC_DEVICE[] = {
    0x12, 0x01, 0x00, 0x02, 0xFF, 0xFF, 0xFF, 0x40,
    0x5E, 0x04, 0x8E, 0x02, 0x14, 0x01, 0x01, 0x02, 0x03, 0x01,
};

static const uint8_t DESC_CONFIGURATION[153] = {
    0x09, 0x02, 0x99, 0x00, 0x04, 0x01, 0x00, 0xA0, 0xFA,
    // Interface 0: gamepad (FF/5D/01), EP 0x81 IN, EP 0x02 OUT
    0x09, 0x04, 0x00, 0x00, 0x02, 0xFF, 0x5D, 0x01, 0x00,
    0x11, 0x21, 0x00, 0x01, 0x01, 0x25, 0x81, 0x14,
    0x00, 0x00, 0x00, 0x00, 0x13, 0x02, 0x08, 0x00, 0x00,
    0x07, 0x05, 0x81, 0x03, 0x20, 0x00, 0x04,
    0x07, 0x05, 0x02, 0x03, 0x20, 0x00, 0x08,
    // Interface 1: headset audio (FF/5D/03), endpoints declared but not opened
    0x09, 0x04, 0x01, 0x00, 0x04, 0xFF, 0x5D, 0x03, 0x00,
    0x1B, 0x21, 0x00, 0x01, 0x01, 0x01, 0x83, 0x40,
    0x01, 0x04, 0x20, 0x16, 0x85, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x16, 0x06, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00,
    0x07, 0x05, 0x83, 0x03, 0x20, 0x00, 0x02,
    0x07, 0x05, 0x04, 0x03, 0x20, 0x00, 0x04,
    0x07, 0x05, 0x85, 0x03, 0x20, 0x00, 0x40,
    0x07, 0x05, 0x06, 0x03, 0x20, 0x00, 0x10,
    // Interface 2: plug-in module (FF/5D/02), endpoint declared but not opened
    0x09, 0x04, 0x02, 0x00, 0x01, 0xFF, 0x5D, 0x02, 0x00,
    0x09, 0x21, 0x00, 0x01, 0x01, 0x22, 0x86, 0x03, 0x00,
    0x07, 0x05, 0x86, 0x03, 0x20, 0x00, 0x10,
    // Interface 3: security (FF/FD/13), iInterface = 4 (XSM3 string)
    0x09, 0x04, 0x03, 0x00, 0x00, 0xFF, 0xFD, 0x13, 0x04,
    0x06, 0x41, 0x00, 0x01, 0x01, 0x03,
};

static const char *const STRINGS[] = {
    NULL,  // 0: language, handled apart
    "\xa9Microsoft Corporation",
    "Xbox 360 Controller",
    NULL,  // 3: serial, from the board id
    "Xbox Security Method 3, Version 1.00, \xa9 2005 Microsoft Corporation. All rights reserved.",
};

// ---------------------------------------------------------------------------
// State

static xinput_status_t status;
static char serial[13];
static uint8_t xsm3_identification[0x1D];

static uint8_t ep_in = 0xFF, ep_out = 0xFF;
static uint8_t in_buf[EP_SIZE];
static uint8_t out_buf[EP_SIZE];

typedef enum { XSM3_IDLE, XSM3_INIT_RECEIVED, XSM3_INIT_READY, XSM3_VERIFY_RECEIVED, XSM3_VERIFY_READY } xsm3_state_t;
static volatile xsm3_state_t xsm3_state = XSM3_IDLE;
static uint8_t xsm3_buf_82[0x22];
static uint8_t xsm3_buf_87[0x16];
static uint8_t xsm3_status_buf[2];

// Auth recovery: if the console asked for identification but did not finish the
// handshake, re-plug in software (a re-plug on a running console authenticates).
#define AUTH_TIMEOUT_US (5 * 1000 * 1000)
#define AUTH_MAX_REPLUGS 2
#define REPLUG_OFF_US (300 * 1000)
static volatile uint64_t ident_time_us;   // 0 = no handshake pending
static uint32_t replugs;                  // since the last successful handshake
// Armed by a new enumeration (console boot, wake, plug) until the first handshake succeeds:
// a later identification on the same connection (e.g. a player-slot move by a console
// plugin) must never trigger a re-plug.
static volatile bool recovery_armed;
static uint64_t reconnect_at_us;          // 0 = not disconnected by us

#define XSM3_INIT_RESPONSE_LEN 0x2E
#define XSM3_VERIFY_RESPONSE_LEN 0x16

// Rumble history: every change of the motor levels the console sends.
#define RUMBLE_RING 64
static rumble_event_t rumble_ring[RUMBLE_RING];

static void rumble_changed(uint8_t left, uint8_t right) {
    status.rumble_l = left;
    status.rumble_r = right;
    rumble_event_t *e = &rumble_ring[status.rumble_count % RUMBLE_RING];
    e->id = ++status.rumble_count;
    e->t_ms = to_ms_since_boot(get_absolute_time());
    e->left = left;
    e->right = right;
}

int xinput_rumble_events(uint32_t since, rumble_event_t *out, int max, bool *lost) {
    uint32_t last = status.rumble_count;
    uint32_t oldest = last > RUMBLE_RING ? last - RUMBLE_RING + 1 : 1;
    uint32_t first = since + 1;
    *lost = first < oldest && since < last;
    if (first < oldest) first = oldest;
    int n = 0;
    for (uint32_t id = first; id <= last && n < max; id++) out[n++] = rumble_ring[(id - 1) % RUMBLE_RING];
    return n;
}

int xinput_player(void) {
    // 0x02-0x05: "flash, then on" player 1-4; 0x06-0x09: "on" player 1-4.
    uint8_t p = status.led;
    if (p >= 0x02 && p <= 0x05) return p - 0x01;
    if (p >= 0x06 && p <= 0x09) return p - 0x05;
    return 0;
}

static uint8_t xsm3_checksum(const uint8_t *packet) {
    uint8_t sum = 0;
    for (uint8_t i = 5; i < packet[4] + 5; i++) sum ^= packet[i];
    return sum;
}

static void make_identity(void) {
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    for (int i = 0; i < 6; i++)
        snprintf(&serial[i * 2], 3, "%02X", id.id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES - 6 + i]);
    // Stock Microsoft identification packet with our 12-char serial at 0x05 and its checksum at 0x1C.
    memcpy(xsm3_identification, xsm3_id_data_ms_controller, sizeof xsm3_identification);
    memcpy(&xsm3_identification[0x05], serial, 12);
    xsm3_identification[0x1C] = xsm3_checksum(xsm3_identification);
}

// ---------------------------------------------------------------------------
// XSM3 control requests (vendor or class, sent by the console after enumeration)

static bool xsm3_control(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req) {
    uint8_t type = req->bmRequestType & 0x60;
    if (type != 0x40 && type != 0x20) return false;

    switch (req->bRequest) {
    case 0x81:  // GET identification: a new handshake starts
        if (stage == CONTROL_STAGE_SETUP) {
            xsm3_initialise_state();
            xsm3_set_identification_data(xsm3_identification);
            xsm3_state = XSM3_IDLE;
            status.authenticated = false;
            if (recovery_armed) ident_time_us = time_us_64();
            log_printf("xsm3: identification requested");
            return tud_control_xfer(rhport, req, xsm3_identification, sizeof xsm3_identification);
        }
        return true;

    case 0x82:  // OUT challenge init; the crypto runs in xinput_task, not in the USB callback
        if (stage == CONTROL_STAGE_SETUP) {
            if (req->wLength < sizeof xsm3_buf_82) {
                log_printf("xsm3: challenge init rejected, len %u", req->wLength);
                return false;
            }
            return tud_control_xfer(rhport, req, xsm3_buf_82, sizeof xsm3_buf_82);
        }
        if (stage == CONTROL_STAGE_DATA) {
            xsm3_state = XSM3_INIT_RECEIVED;
            log_printf("xsm3: challenge init received");
        }
        return true;

    case 0x83:  // GET response to the last challenge
        if (stage == CONTROL_STAGE_SETUP) {
            uint16_t len;
            if (xsm3_state == XSM3_INIT_READY) len = XSM3_INIT_RESPONSE_LEN;
            else if (xsm3_state == XSM3_VERIFY_READY) len = XSM3_VERIFY_RESPONSE_LEN;
            else {
                log_printf("xsm3: response requested in state %d, rejected", xsm3_state);
                return false;
            }
            if (req->wLength < len) len = req->wLength;
            if (xsm3_state == XSM3_VERIFY_READY) {
                status.authenticated = true;
                status.auth_count++;
                ident_time_us = 0;
                replugs = 0;
                recovery_armed = false;
                log_printf("xsm3: authenticated");
            }
            xsm3_state = XSM3_IDLE;
            return tud_control_xfer(rhport, req, xsm3_challenge_response, len);
        }
        return true;

    case 0x84:  // keep-alive
        if (stage == CONTROL_STAGE_SETUP) return tud_control_xfer(rhport, req, NULL, 0);
        return true;

    case 0x86:  // GET state: 1 = processing, 2 = response ready
        if (stage == CONTROL_STAGE_SETUP) {
            bool ready = xsm3_state == XSM3_INIT_READY || xsm3_state == XSM3_VERIFY_READY;
            xsm3_status_buf[0] = ready ? 2 : 1;
            xsm3_status_buf[1] = 0;
            uint16_t len = req->wLength < 2 ? req->wLength : 2;
            return tud_control_xfer(rhport, req, xsm3_status_buf, len);
        }
        return true;

    case 0x87:  // OUT verify challenge
        if (stage == CONTROL_STAGE_SETUP) {
            if (req->wLength < sizeof xsm3_buf_87) {
                log_printf("xsm3: verify rejected, len %u", req->wLength);
                return false;
            }
            return tud_control_xfer(rhport, req, xsm3_buf_87, sizeof xsm3_buf_87);
        }
        if (stage == CONTROL_STAGE_DATA) {
            xsm3_state = XSM3_VERIFY_RECEIVED;
            log_printf("xsm3: verify received");
        }
        return true;

    default:
        if (stage == CONTROL_STAGE_SETUP)
            log_printf("usb: unhandled request type 0x%02x req 0x%02x wValue 0x%04x wIndex 0x%04x len %u",
                       req->bmRequestType, req->bRequest, req->wValue, req->wIndex, req->wLength);
        return false;
    }
}

// ---------------------------------------------------------------------------
// TinyUSB application class driver: claims the 4 interfaces, opens only the gamepad endpoints.

static void drv_init(void) {
    ep_in = ep_out = 0xFF;
}

static bool drv_deinit(void) {
    drv_init();
    return true;
}

static void drv_reset(uint8_t rhport) {
    (void)rhport;
    drv_init();
}

static uint16_t drv_open(uint8_t rhport, tusb_desc_interface_t const *itf, uint16_t max_len) {
    TU_VERIFY(itf->bInterfaceClass == 0xFF, 0);
    uint16_t len = sizeof(tusb_desc_interface_t);
    uint8_t const *p = tu_desc_next(itf);

    // Class-specific descriptor (0x21 for the XInput interfaces, 0x41 for security).
    if (len < max_len && (p[1] == 0x21 || p[1] == 0x41)) {
        len += p[0];
        p = tu_desc_next(p);
    }

    bool gamepad = itf->bInterfaceSubClass == 0x5D && itf->bInterfaceProtocol == 0x01;
    for (uint8_t i = 0; i < itf->bNumEndpoints; i++) {
        tusb_desc_endpoint_t const *ep = (tusb_desc_endpoint_t const *)p;
        TU_VERIFY(tu_desc_type(ep) == TUSB_DESC_ENDPOINT, 0);
        if (gamepad) {
            TU_VERIFY(usbd_edpt_open(rhport, ep), 0);
            if (tu_edpt_dir(ep->bEndpointAddress) == TUSB_DIR_IN) ep_in = ep->bEndpointAddress;
            else ep_out = ep->bEndpointAddress;
        }
        len += sizeof(tusb_desc_endpoint_t);
        p = tu_desc_next(p);
    }
    if (gamepad && ep_out != 0xFF) usbd_edpt_xfer(rhport, ep_out, out_buf, EP_SIZE);

    TU_VERIFY(max_len >= len, 0);
    return len;
}

static void handle_out_report(const uint8_t *r, uint32_t n) {
    if (n >= 3 && r[0] == 0x01) {          // LED
        if (status.led != r[2]) log_printf("console led pattern 0x%02x", r[2]);
        status.led = r[2];
    } else if (n >= 5 && r[0] == 0x00) {   // rumble: 00 08 00 <left> <right> 00 00 00
        if (r[3] != status.rumble_l || r[4] != status.rumble_r) rumble_changed(r[3], r[4]);
    }
}

static bool drv_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t n) {
    if (ep_addr == ep_out) {
        if (result == XFER_RESULT_SUCCESS) handle_out_report(out_buf, n);
        usbd_edpt_xfer(rhport, ep_out, out_buf, EP_SIZE);
    }
    return true;
}

static const usbd_class_driver_t DRIVER = {
    .name = "XINPUT",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = xsm3_control,
    .xfer_cb = drv_xfer_cb,
    .sof = NULL,
};

usbd_class_driver_t const *usbd_app_driver_get_cb(uint8_t *count) {
    *count = 1;
    return &DRIVER;
}

// Vendor requests (any recipient) bypass class drivers in TinyUSB.
bool tud_vendor_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *req) {
    return xsm3_control(rhport, stage, req);
}

// ---------------------------------------------------------------------------
// Descriptor and bus callbacks

uint8_t const *tud_descriptor_device_cb(void) { return DESC_DEVICE; }

uint8_t const *tud_descriptor_configuration_cb(uint8_t index) {
    return index == 0 ? DESC_CONFIGURATION : NULL;
}

uint16_t const *tud_descriptor_string_cb(uint8_t index, uint16_t langid) {
    (void)langid;
    static uint16_t buf[96];
    size_t n;
    if (index == 0) {
        buf[1] = 0x0409;
        n = 1;
    } else {
        const char *s = index == 3 ? serial : index < 5 ? STRINGS[index] : NULL;
        if (!s) return NULL;
        n = strlen(s);
        if (n > 95) n = 95;
        for (size_t i = 0; i < n; i++) buf[1 + i] = (uint8_t)s[i];  // Latin-1 -> UTF-16 (keeps the (c) sign)
    }
    buf[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return buf;
}

void tud_mount_cb(void) {
    recovery_armed = true;
    status.mounted = true;
    status.mount_count++;
    log_printf("usb: mounted by the console");
}

void tud_umount_cb(void) {
    status.mounted = false;
    status.authenticated = false;
    status.led = 0;
    ident_time_us = 0;
    if (status.rumble_l || status.rumble_r) rumble_changed(0, 0);  // motors stop with the console
    log_printf("usb: unmounted");
}

void tud_suspend_cb(bool remote_wakeup_en) {
    status.suspended = true;
    log_printf("usb: suspended (remote wakeup %s)", remote_wakeup_en ? "enabled" : "disabled");
}

void tud_resume_cb(void) {
    status.suspended = false;
    log_printf("usb: resumed");
}

// ---------------------------------------------------------------------------

bool xinput_wake(void) {
    if (tud_mounted() && !tud_suspended()) return false;

    // A 360 in standby is not a normal USB suspend, so tud_remote_wakeup() does not apply.
    // A genuine wired controller instead drives D+ low / D- high for ~11 ms (measured by
    // the OGX-Mini 2026 authors); take the lines from the USB controller for that time.
    const uint32_t mask = USB_SIE_CTRL_DIRECT_EN_BITS | USB_SIE_CTRL_DIRECT_DP_BITS | USB_SIE_CTRL_DIRECT_DM_BITS;
    hw_write_masked(&usb_hw->sie_ctrl, USB_SIE_CTRL_DIRECT_EN_BITS | USB_SIE_CTRL_DIRECT_DM_BITS, mask);
    sleep_us(11087);
    hw_clear_bits(&usb_hw->sie_ctrl, mask);

    status.wake_count++;
    log_printf("wake signal sent (mounted=%d suspended=%d)", tud_mounted(), tud_suspended());
    return true;
}

void xinput_init(void) {
    make_identity();
    xsm3_initialise_state();
    xsm3_set_identification_data(xsm3_identification);
    log_printf("xinput: serial %s", serial);
}

static void send_report(void) {
    if (!tud_ready() || ep_in == 0xFF || usbd_edpt_busy(RHPORT, ep_in)) return;
    const pad_state_t *s = pad_get();
    uint8_t *r = in_buf;
    memset(r, 0, 20);
    r[0] = 0x00;
    r[1] = 20;
    r[2] = (uint8_t)(s->buttons & 0xFF);
    r[3] = (uint8_t)(s->buttons >> 8);
    r[4] = s->lt;
    r[5] = s->rt;
    memcpy(&r[6], &s->lx, 2);   // little-endian int16, like the RP2040
    memcpy(&r[8], &s->ly, 2);
    memcpy(&r[10], &s->rx, 2);
    memcpy(&r[12], &s->ry, 2);
    if (usbd_edpt_claim(RHPORT, ep_in)) {
        usbd_edpt_xfer(RHPORT, ep_in, r, 20);
        usbd_edpt_release(RHPORT, ep_in);
    }
}

static void auth_recovery(void) {
    uint64_t now = time_us_64();
    if (reconnect_at_us) {
        if (now >= reconnect_at_us) {
            reconnect_at_us = 0;
            tud_connect();
            log_printf("usb: reconnected");
        }
        return;
    }
    uint64_t t = ident_time_us;
    if (!t || !recovery_armed || status.authenticated || !tud_mounted() || tud_suspended() || now - t < AUTH_TIMEOUT_US) return;
    ident_time_us = 0;
    if (replugs >= AUTH_MAX_REPLUGS) {
        log_printf("xsm3: handshake stalled, no re-plug left (state %d)", xsm3_state);
        return;
    }
    replugs++;
    log_printf("xsm3: handshake stalled (state %d), re-plug %lu/%d", xsm3_state, (unsigned long)replugs,
               AUTH_MAX_REPLUGS);
    xsm3_state = XSM3_IDLE;
    tud_disconnect();
    reconnect_at_us = now + REPLUG_OFF_US;
}

void xinput_task(void) {
    if (xsm3_state == XSM3_INIT_RECEIVED) {
        // libxsm3 (7f1b78c) keeps xsm3_has_kv_keys set across xsm3_initialise_state(), which
        // zeroes the keys: every handshake after the first would use all-zero keys and the
        // console stops after the challenge. The first pass extracts the console id, then
        // the keys are rebuilt from it and the challenge is answered again with them.
        xsm3_do_challenge_init(xsm3_buf_82);
        xsm3_generate_kv_keys(xsm3_console_id);
        xsm3_do_challenge_init(xsm3_buf_82);
        xsm3_state = XSM3_INIT_READY;
    } else if (xsm3_state == XSM3_VERIFY_RECEIVED) {
        xsm3_do_challenge_verify(xsm3_buf_87);
        xsm3_state = XSM3_VERIFY_READY;
    }
    status.mounted = tud_mounted();
    status.suspended = tud_suspended();
    auth_recovery();
    send_report();
}

const xinput_status_t *xinput_status(void) { return &status; }
