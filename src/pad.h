#ifndef PAD_PAD_H
#define PAD_PAD_H

#include <stdbool.h>
#include <stdint.h>

// Button bits, in XInput report order: low byte = report byte 2, high byte = report byte 3.
enum {
    BTN_UP = 1u << 0, BTN_DOWN = 1u << 1, BTN_LEFT = 1u << 2, BTN_RIGHT = 1u << 3,
    BTN_START = 1u << 4, BTN_BACK = 1u << 5, BTN_LS = 1u << 6, BTN_RS = 1u << 7,
    BTN_LB = 1u << 8, BTN_RB = 1u << 9, BTN_GUIDE = 1u << 10,
    BTN_A = 1u << 12, BTN_B = 1u << 13, BTN_X = 1u << 14, BTN_Y = 1u << 15,
};

typedef struct {
    uint16_t buttons;
    uint8_t lt, rt;
    int16_t lx, ly, rx, ry;
} pad_state_t;

// Current state sent to the console (updated by pad_task for timed presses).
const pad_state_t *pad_get(void);

// Parses "a", "a+b", "dpad_up+lb"...; returns false on an unknown name.
bool pad_parse_buttons(const char *names, uint16_t *mask);

// Presses buttons; ms > 0 releases them automatically after ms, 0 holds them.
void pad_press(uint16_t mask, uint32_t ms);
void pad_release(uint16_t mask);
void pad_stick(bool right, int16_t x, int16_t y);
void pad_trigger(bool right, uint8_t value);
// Back to neutral: no button, sticks centred, triggers released.
void pad_neutral(void);

// Releases what a client left held (untimed buttons, sticks, triggers); timed presses finish.
void pad_release_held(void);

// True while a timed press or a sequence is still pending.
bool pad_busy(void);

// Parses an absolute pad state from tokens: button combos ("a", "a+lb"), "none",
// "lt=0..255", "rt=0..255", "ls=x,y", "rs=x,y" (-32768..32767, y up is positive).
// Anything not given is released / centred. Returns NULL or an error message.
const char *pad_parse_state(char *const *tokens, int n, pad_state_t *out);

// Replaces the whole state at once (one USB report); cancels timed presses and any sequence.
void pad_set(const pad_state_t *s);

// Plays steps[i] for ms[i] each, timed by the Pico, then goes neutral. Replaces any running
// sequence and timed press. Other commands still apply on top until the next step.
#define PAD_SEQ_MAX 64
void pad_seq_start(const pad_state_t *steps, const uint16_t *ms, int n);
void pad_seq_stop(void);
// Index of the step being played and the step count; false when no sequence runs.
bool pad_seq_running(int *step, int *count);

void pad_task(void);

#endif
