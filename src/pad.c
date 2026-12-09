#include "pad.h"

#include <string.h>
#include <strings.h>

#include "pico/time.h"

static pad_state_t state;
static absolute_time_t release_at[16];
static uint16_t timed;  // buttons with a pending automatic release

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
}

void pad_release_held(void) {
    uint16_t keep = state.buttons & timed;
    memset(&state, 0, sizeof state);
    state.buttons = keep;
}

bool pad_busy(void) { return timed != 0; }

void pad_task(void) {
    if (!timed) return;
    absolute_time_t now = get_absolute_time();
    for (int i = 0; i < 16; i++) {
        uint16_t bit = (uint16_t)(1u << i);
        if ((timed & bit) && absolute_time_diff_us(now, release_at[i]) <= 0) {
            state.buttons &= (uint16_t)~bit;
            timed &= (uint16_t)~bit;
        }
    }
}
