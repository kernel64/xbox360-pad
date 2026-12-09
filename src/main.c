// xbox360-pad: a Pico W seen by the Xbox 360 as a wired controller, driven over Wi-Fi.
// It can wake the console from standby and press buttons for test automation.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "pico/stdlib.h"
#include "pico/cyw43_arch.h"
#include "hardware/watchdog.h"
#include "tusb.h"

#include "log.h"
#include "net.h"
#include "pad.h"
#include "xinput.h"

#define GUIDE_DEFAULT_MS 150
#define PRESS_DEFAULT_MS 100
#define PRESS_MAX_MS 30000

static const char HELP[] =
    "ok commands: ping | state | wake | guide [ms] | press <btn[+btn]> [ms] | hold <btn[+btn]> | "
    "release [btn[+btn]|all] | stick <l|r> <x> <y> | trigger <l|r> <0-255> | neutral | log [clear] | reboot. "
    "buttons: a b x y lb rb ls rs start back guide up down left right";

static bool reboot_pending;

void client_disconnected(void) {
    pad_release_held();
}

static bool parse_long(const char *s, long lo, long hi, long *out) {
    if (!s) return false;
    char *end;
    long v = strtol(s, &end, 10);
    if (*end || end == s || v < lo || v > hi) return false;
    *out = v;
    return true;
}

static void state_reply(char *out, size_t cap) {
    const xinput_status_t *x = xinput_status();
    const pad_state_t *p = pad_get();
    const char *usb = !x->mounted ? "off" : x->suspended ? "suspended" : "on";
    int32_t rssi = 0;
    if (net_up()) cyw43_wifi_get_rssi(&cyw43_state, &rssi);
    snprintf(out, cap,
             "ok version=%s console=%s auth=%s led=0x%02x wifi=%s ip=%s rssi=%d "
             "buttons=0x%04x lt=%u rt=%u ls=%d,%d rs=%d,%d mounts=%lu auths=%lu wakes=%lu uptime=%lu",
             PAD_VERSION, usb, x->authenticated ? "yes" : "no", x->led, net_up() ? "up" : "down", net_ip(),
             (int)rssi, p->buttons, p->lt, p->rt, p->lx, p->ly, p->rx, p->ry,
             (unsigned long)x->mount_count, (unsigned long)x->auth_count, (unsigned long)x->wake_count,
             (unsigned long)(to_ms_since_boot(get_absolute_time()) / 1000));
}

void command_run(char *line, char *out, size_t cap) {
    char *argv[5] = {0};
    int argc = 0;
    for (char *tok = strtok(line, " \t"); tok && argc < 5; tok = strtok(NULL, " \t")) argv[argc++] = tok;
    if (!argc) { snprintf(out, cap, "err empty"); return; }
    const char *cmd = argv[0];
    long a, b;
    uint16_t mask;

    if (!strcasecmp(cmd, "ping")) {
        snprintf(out, cap, "ok pong");
    } else if (!strcasecmp(cmd, "help")) {
        snprintf(out, cap, "%s", HELP);
    } else if (!strcasecmp(cmd, "state")) {
        state_reply(out, cap);
    } else if (!strcasecmp(cmd, "wake")) {
        if (xinput_wake()) snprintf(out, cap, "ok wake sent");
        else snprintf(out, cap, "err console is already on");
    } else if (!strcasecmp(cmd, "guide")) {
        // Console off: the Guide button is the power-on, sent as the wake signal.
        a = GUIDE_DEFAULT_MS;
        if (argc > 1 && !parse_long(argv[1], 1, PRESS_MAX_MS, &a)) { snprintf(out, cap, "err bad duration"); return; }
        if (xinput_wake()) {
            snprintf(out, cap, "ok wake sent");
        } else {
            pad_press(BTN_GUIDE, (uint32_t)a);
            snprintf(out, cap, "ok guide %ld ms", a);
        }
    } else if (!strcasecmp(cmd, "press") || !strcasecmp(cmd, "hold")) {
        bool hold = !strcasecmp(cmd, "hold");
        if (argc < 2 || !pad_parse_buttons(argv[1], &mask)) { snprintf(out, cap, "err unknown button"); return; }
        a = hold ? 0 : PRESS_DEFAULT_MS;
        if (!hold && argc > 2 && !parse_long(argv[2], 1, PRESS_MAX_MS, &a)) { snprintf(out, cap, "err bad duration"); return; }
        if (!xinput_status()->mounted) { snprintf(out, cap, "err console is off (use wake)"); return; }
        pad_press(mask, (uint32_t)a);
        snprintf(out, cap, hold ? "ok held" : "ok pressed %ld ms", a);
    } else if (!strcasecmp(cmd, "release")) {
        if (argc < 2 || !strcasecmp(argv[1], "all")) mask = 0xFFFF;
        else if (!pad_parse_buttons(argv[1], &mask)) { snprintf(out, cap, "err unknown button"); return; }
        pad_release(mask);
        snprintf(out, cap, "ok released");
    } else if (!strcasecmp(cmd, "stick")) {
        if (argc < 4 || (strcasecmp(argv[1], "l") && strcasecmp(argv[1], "r")) ||
            !parse_long(argv[2], -32768, 32767, &a) || !parse_long(argv[3], -32768, 32767, &b)) {
            snprintf(out, cap, "err usage: stick <l|r> <x> <y> (-32768..32767, y up is positive)");
            return;
        }
        pad_stick(!strcasecmp(argv[1], "r"), (int16_t)a, (int16_t)b);
        snprintf(out, cap, "ok stick");
    } else if (!strcasecmp(cmd, "trigger")) {
        if (argc < 3 || (strcasecmp(argv[1], "l") && strcasecmp(argv[1], "r")) || !parse_long(argv[2], 0, 255, &a)) {
            snprintf(out, cap, "err usage: trigger <l|r> <0-255>");
            return;
        }
        pad_trigger(!strcasecmp(argv[1], "r"), (uint8_t)a);
        snprintf(out, cap, "ok trigger");
    } else if (!strcasecmp(cmd, "neutral")) {
        pad_neutral();
        snprintf(out, cap, "ok neutral");
    } else if (!strcasecmp(cmd, "log")) {
        if (argc > 1 && !strcasecmp(argv[1], "clear")) {
            log_clear();
            snprintf(out, cap, "ok log cleared");
        } else {
            // One reply = one line for the client: send the log with '|' between lines.
            size_t n = snprintf(out, cap, "ok ");
            n += log_read(out + n, cap - n - 1);
            out[n] = '\0';
            for (size_t i = 3; i < n; i++) if (out[i] == '\n') out[i] = '|';
            while (n > 3 && out[n - 1] == '|') out[--n] = '\0';
        }
    } else if (!strcasecmp(cmd, "reboot")) {
        reboot_pending = true;
        snprintf(out, cap, "ok rebooting");
    } else {
        snprintf(out, cap, "err unknown command (try help)");
    }
}

static void led_task(void) {
    // Fast blink: no Wi-Fi. Slow blink: Wi-Fi up, console off. Solid: console on.
    static bool on;
    static absolute_time_t next;
    if (absolute_time_diff_us(get_absolute_time(), next) > 0) return;
    const xinput_status_t *x = xinput_status();
    bool want;
    uint32_t period;
    if (!net_up())               { want = !on; period = 125; }
    else if (!x->mounted)        { want = !on; period = 1000; }
    else                         { want = true; period = 250; }
    if (want != on) {
        on = want;
        cyw43_arch_gpio_put(CYW43_WL_GPIO_LED_PIN, on);
    }
    next = make_timeout_time_ms(period);
}

int main(void) {
    stdio_init_all();
    log_printf("xbox360-pad %s starting", PAD_VERSION);

    // Wi-Fi chip first (it blocks for a moment), then USB, so the console never waits on enumeration.
    if (cyw43_arch_init()) {
        log_printf("cyw43 init failed");
    } else {
        net_init();
    }
    xinput_init();
    tud_init(0);

    absolute_time_t reboot_at = nil_time;
    for (;;) {
        tud_task();
        xinput_task();
        pad_task();
        cyw43_arch_poll();
        net_task();
        led_task();
        if (reboot_pending && is_nil_time(reboot_at)) reboot_at = make_timeout_time_ms(200);  // let the reply go out
        if (!is_nil_time(reboot_at) && absolute_time_diff_us(get_absolute_time(), reboot_at) <= 0)
            watchdog_reboot(0, 0, 0);
    }
}
