#include "pad.h"

#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "pico/time.h"

static pad_state_t state;
static absolute_time_t release_at[16];
static uint16_t timed;  // buttons with a pending automatic release

static pad_state_t seq_steps[PAD_SEQ_MAX];
static uint16_t seq_ms[PAD_SEQ_MAX];
static int seq_count, seq_index = -1;  // -1 = no sequence
static absolute_time_t seq_next;

static const struct { const char *name; uint16_t bit; } NAMES[] = {
    {"up", BTN_UP}, {"down", BTN_DOWN}, {"left", BTN_LEFT}, {"right", BTN_RIGHT},
    {"dpad_up", BTN_UP}, {"dpad_down", BTN_DOWN}, {"dpad_left", BTN_LEFT}, {"dpad_right", BTN_RIGHT},
    {"start", BTN_START}, {"back", BTN_BACK}, {"ls", BTN_LS}, {"rs", BTN_RS},
    {"lb", BTN_LB}, {"rb", BTN_RB}, {"guide", BTN_GUIDE}, {"home", BTN_GUIDE},
    {"a", BTN_A}, {"b", BTN_B}, {"x", BTN_X}, {"y", BTN_Y},
};

const pad_state_t *pad_get(void) { return &state; }

bool pad_parse_buttons(const char *names, uint16_t *mask) {
    uint16_t m = 0;
    const char *p = names;
    while (*p) {
        const char *end = strchr(p, '+');
        size_t len = end ? (size_t)(end - p) : strlen(p);
        bool found = false;
        for (size_t i = 0; i < sizeof NAMES / sizeof NAMES[0]; i++) {
            if (strlen(NAMES[i].name) == len && strncasecmp(NAMES[i].name, p, len) == 0) {
                m |= NAMES[i].bit;
                found = true;
                break;
            }
        }
        if (!found) return false;
        if (!end) break;
        p = end + 1;
    }
    if (!m) return false;
    *mask = m;
    return true;
}

void pad_press(uint16_t mask, uint32_t ms) {
    state.buttons |= mask;
    for (int i = 0; i < 16; i++) {
        if (!(mask & (1u << i))) continue;
        if (ms) {
            release_at[i] = make_timeout_time_ms(ms);
            timed |= (uint16_t)(1u << i);
        } else {
            timed &= (uint16_t)~(1u << i);
        }
    }
}

void pad_release(uint16_t mask) {
    state.buttons &= (uint16_t)~mask;
    timed &= (uint16_t)~mask;
}

void pad_stick(bool right, int16_t x, int16_t y) {
    if (right) { state.rx = x; state.ry = y; }
    else       { state.lx = x; state.ly = y; }
}

void pad_trigger(bool right, uint8_t value) {
    if (right) state.rt = value;
    else       state.lt = value;
}

void pad_neutral(void) {
    memset(&state, 0, sizeof state);
    timed = 0;
    seq_index = -1;
}

static bool parse_int(const char *s, long lo, long hi, long *out) {
    char *end;
    long v = strtol(s, &end, 10);
    if (end == s || *end || v < lo || v > hi) return false;
    *out = v;
    return true;
}

static bool parse_xy(const char *s, int16_t *x, int16_t *y) {
    char buf[24];
    long a, b;
    const char *comma = strchr(s, ',');
    if (!comma || (size_t)(comma - s) >= sizeof buf) return false;
    memcpy(buf, s, (size_t)(comma - s));
    buf[comma - s] = '\0';
    if (!parse_int(buf, -32768, 32767, &a) || !parse_int(comma + 1, -32768, 32767, &b)) return false;
    *x = (int16_t)a;
    *y = (int16_t)b;
    return true;
}

const char *pad_parse_state(char *const *tokens, int n, pad_state_t *out) {
    memset(out, 0, sizeof *out);
    for (int i = 0; i < n; i++) {
        const char *t = tokens[i];
        long v;
        uint16_t mask;
        if (!strncasecmp(t, "lt=", 3) || !strncasecmp(t, "rt=", 3)) {
            if (!parse_int(t + 3, 0, 255, &v)) return "bad trigger value (0-255)";
            if (t[0] == 'l' || t[0] == 'L') out->lt = (uint8_t)v;
            else out->rt = (uint8_t)v;
        } else if (!strncasecmp(t, "ls=", 3)) {
            if (!parse_xy(t + 3, &out->lx, &out->ly)) return "bad stick value (ls=x,y, -32768..32767)";
        } else if (!strncasecmp(t, "rs=", 3)) {
            if (!parse_xy(t + 3, &out->rx, &out->ry)) return "bad stick value (rs=x,y, -32768..32767)";
        } else if (!strcasecmp(t, "none") || !strcasecmp(t, "neutral") || !strcasecmp(t, "wait")) {
            // nothing pressed
        } else if (pad_parse_buttons(t, &mask)) {
            out->buttons |= mask;
        } else {
            return "unknown button or field";
        }
    }
    return NULL;
}

void pad_set(const pad_state_t *s) {
    state = *s;
    timed = 0;
    seq_index = -1;
}

void pad_seq_start(const pad_state_t *steps, const uint16_t *ms, int n) {
    if (n > PAD_SEQ_MAX) n = PAD_SEQ_MAX;
    memcpy(seq_steps, steps, (size_t)n * sizeof *steps);
    memcpy(seq_ms, ms, (size_t)n * sizeof *ms);
    seq_count = n;
    timed = 0;
    seq_index = 0;
    state = seq_steps[0];
    seq_next = make_timeout_time_ms(seq_ms[0]);
}

void pad_seq_stop(void) { seq_index = -1; }

bool pad_seq_running(int *step, int *count) {
    if (seq_index < 0) return false;
    *step = seq_index;
    *count = seq_count;
    return true;
}

void pad_release_held(void) {
    uint16_t keep = state.buttons & timed;
    memset(&state, 0, sizeof state);
    state.buttons = keep;
}

bool pad_busy(void) { return timed != 0 || seq_index >= 0; }

void pad_task(void) {
    absolute_time_t now = get_absolute_time();
    if (seq_index >= 0 && absolute_time_diff_us(now, seq_next) <= 0) {
        // Schedule from the planned time, not from now: no drift over long sequences.
        if (++seq_index < seq_count) {
            state = seq_steps[seq_index];
            seq_next = delayed_by_ms(seq_next, seq_ms[seq_index]);
        } else {
            seq_index = -1;
            memset(&state, 0, sizeof state);
        }
    }
    if (!timed) return;
    for (int i = 0; i < 16; i++) {
        uint16_t bit = (uint16_t)(1u << i);
        if ((timed & bit) && absolute_time_diff_us(now, release_at[i]) <= 0) {
            state.buttons &= (uint16_t)~bit;
            timed &= (uint16_t)~bit;
        }
    }
}
