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
#include "ota.h"
#include "pad.h"
#include "xinput.h"

#define GUIDE_DEFAULT_MS 150
#define PRESS_DEFAULT_MS 100
#define PRESS_MAX_MS 30000

#define SEQ_TOTAL_MAX_MS 600000

static const char HELP[] =
    "ok commands: ping | state | wake | guide [ms] | press <btn[+btn]> [ms] | hold <btn[+btn]> | "
    "release [btn[+btn]|all] | stick <l|r> <x> <y> | trigger <l|r> <0-255> | neutral | "
    "set <fields> | seq <fields> <ms>; <fields> <ms>; ... | seq stop | rumble [since_id] | log [clear] | reboot | "
    "ota <size> <crc32 hex> (then the .bin bytes). "
    "fields: btn[+btn] none lt=0-255 rt=0-255 ls=x,y rs=x,y. "
    "buttons: a b x y lb rb ls rs start back guide up down left right";

static bool reboot_pending;

// The client that last changed the inputs: only its disconnection releases what is held,
// so a second client that only reads (state, rumble) never cancels another one's hold.
static int input_owner = -1;

void client_disconnected(int id) {
    if (id != input_owner) return;
    input_owner = -1;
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
    char seq[16] = "idle";
    int step, count;
    if (pad_seq_running(&step, &count)) snprintf(seq, sizeof seq, "%d/%d", step + 1, count);
    snprintf(out, cap,
             "ok version=%s console=%s auth=%s player=%d led=0x%02x wifi=%s ip=%s rssi=%d "
             "buttons=0x%04x lt=%u rt=%u ls=%d,%d rs=%d,%d rumble=%u,%u rumble_last=%lu seq=%s "
             "mounts=%lu auths=%lu wakes=%lu uptime=%lu",
             PAD_VERSION, usb, x->authenticated ? "yes" : "no", xinput_player(), x->led, net_up() ? "up" : "down",
             net_ip(), (int)rssi, p->buttons, p->lt, p->rt, p->lx, p->ly, p->rx, p->ry, x->rumble_l, x->rumble_r,
             (unsigned long)x->rumble_count, seq, (unsigned long)x->mount_count, (unsigned long)x->auth_count,
             (unsigned long)x->wake_count, (unsigned long)(to_ms_since_boot(get_absolute_time()) / 1000));
}

#define MAX_TOKENS 16

static int split(char *s, char **tok, int max) {
    int n = 0;
    char *save;
    for (char *t = strtok_r(s, " \t", &save); t && n < max; t = strtok_r(NULL, " \t", &save)) tok[n++] = t;
    return n;
}

// "a+b 100; wait 50; lt=255 ls=0,32767 300" -> steps; each step ends with its duration in ms.
static void seq_command(char *rest, char *out, size_t cap) {
    static pad_state_t steps[PAD_SEQ_MAX];
    static uint16_t ms[PAD_SEQ_MAX];
    int n = 0;
    long total = 0, d;
    char *save;
    for (char *part = strtok_r(rest, ";", &save); part; part = strtok_r(NULL, ";", &save)) {
        char *tok[MAX_TOKENS];
        int k = split(part, tok, MAX_TOKENS);
        if (!k) continue;
        if (n == PAD_SEQ_MAX) { snprintf(out, cap, "err too many steps (max %d)", PAD_SEQ_MAX); return; }
        if (!parse_long(tok[k - 1], 1, PRESS_MAX_MS, &d)) {
            snprintf(out, cap, "err step %d: must end with a duration in ms (1-%d)", n + 1, PRESS_MAX_MS);
            return;
        }
        const char *err = pad_parse_state(tok, k - 1, &steps[n]);
        if (err) { snprintf(out, cap, "err step %d: %s", n + 1, err); return; }
        ms[n++] = (uint16_t)d;
        total += d;
    }
    if (!n) { snprintf(out, cap, "err usage: seq <fields> <ms>; <fields> <ms>; ..."); return; }
    if (total > SEQ_TOTAL_MAX_MS) { snprintf(out, cap, "err sequence longer than %d ms", SEQ_TOTAL_MAX_MS); return; }
    pad_seq_start(steps, ms, n);
    snprintf(out, cap, "ok seq %d steps %ld ms", n, total);
}

static void rumble_command(const char *arg, char *out, size_t cap) {
    long since = 0;
    if (arg && !parse_long(arg, 0, 0x7FFFFFFF, &since)) { snprintf(out, cap, "err usage: rumble [since_id]"); return; }
    static rumble_event_t ev[64];
    bool lost;
    int k = xinput_rumble_events((uint32_t)since, ev, 64, &lost);
    const xinput_status_t *x = xinput_status();
    size_t n = (size_t)snprintf(out, cap, "ok now=%lu last=%lu cur=%u,%u lost=%d n=%d",
                                (unsigned long)to_ms_since_boot(get_absolute_time()),
                                (unsigned long)x->rumble_count, x->rumble_l, x->rumble_r, lost, k);
    for (int i = 0; i < k && n < cap; i++)
        n += (size_t)snprintf(out + n, cap - n, " %lu:%lu:%u:%u", (unsigned long)ev[i].id,
                              (unsigned long)ev[i].t_ms, ev[i].left, ev[i].right);
}

void command_run(int client, char *line, char *out, size_t cap) {
    char *save;
    char *cmd = strtok_r(line, " \t", &save);
    if (!cmd) { snprintf(out, cap, "err empty"); return; }
    char *rest = strtok_r(NULL, "", &save);  // everything after the command
    if (!rest) rest = "";

    static const char *const WRITES[] = {"guide", "press", "hold", "release", "stick", "trigger",
                                         "neutral", "set", "seq"};
    for (size_t i = 0; i < sizeof WRITES / sizeof WRITES[0]; i++)
        if (!strcasecmp(cmd, WRITES[i])) input_owner = client;

    if (!strcasecmp(cmd, "seq")) {
        char *t[2];
        char copy[16];
        snprintf(copy, sizeof copy, "%s", rest);
        if (split(copy, t, 2) == 1 && !strcasecmp(t[0], "stop")) {
            pad_seq_stop();
            pad_neutral();
            snprintf(out, cap, "ok seq stopped");
            return;
        }
        if (!xinput_status()->mounted) { snprintf(out, cap, "err console is off (use wake)"); return; }
        seq_command(rest, out, cap);
        return;
    }

    char *argv[MAX_TOKENS + 1] = {0};
    argv[0] = cmd;
    int argc = 1 + split(rest, argv + 1, MAX_TOKENS);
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
    } else if (!strcasecmp(cmd, "set")) {
        pad_state_t s;
        const char *err = pad_parse_state(argv + 1, argc - 1, &s);
        if (err) { snprintf(out, cap, "err %s", err); return; }
        if (!xinput_status()->mounted) { snprintf(out, cap, "err console is off (use wake)"); return; }
        pad_set(&s);
        snprintf(out, cap, "ok set");
    } else if (!strcasecmp(cmd, "rumble")) {
        rumble_command(argc > 1 ? argv[1] : NULL, out, cap);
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
    } else if (!strcasecmp(cmd, "ota")) {
        char *end;
        unsigned long size = argc > 2 ? strtoul(argv[1], &end, 10) : 0;
        unsigned long crc = argc > 2 ? strtoul(argv[2], &end, 16) : 0;
        if (argc < 3 || !size) { snprintf(out, cap, "err usage: ota <size> <crc32 hex>, then the .bin bytes"); return; }
        const char *err = ota_begin(client, (uint32_t)size, (uint32_t)crc, net_send_line);
        if (err) { snprintf(out, cap, "err ota: %s", err); return; }
        pad_neutral();  // nothing stays pressed while the firmware is replaced
        snprintf(out, cap, "ok send %lu bytes", size);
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
        ota_task();
        led_task();
        if (reboot_pending && is_nil_time(reboot_at)) reboot_at = make_timeout_time_ms(200);  // let the reply go out
        if (!is_nil_time(reboot_at) && absolute_time_diff_us(get_absolute_time(), reboot_at) <= 0)
            watchdog_reboot(0, 0, 0);
    }
}
