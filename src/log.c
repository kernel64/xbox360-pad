#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "pico/time.h"

#define LOG_SIZE 4096

static char ring[LOG_SIZE];
static size_t head;   // next write position
static size_t used;   // bytes stored (<= LOG_SIZE)

static void ring_put(const char *s, size_t n) {
    for (size_t i = 0; i < n; i++) {
        ring[head] = s[i];
        head = (head + 1) % LOG_SIZE;
        if (used < LOG_SIZE) used++;
    }
}

void log_printf(const char *fmt, ...) {
    char line[160];
    uint32_t ms = to_ms_since_boot(get_absolute_time());
    int n = snprintf(line, sizeof line, "[%lu.%03lu] ", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + n, sizeof line - (size_t)n - 1, fmt, ap);
    va_end(ap);
    size_t len = (size_t)n + (m < 0 ? 0 : (size_t)m);
    if (len > sizeof line - 2) len = sizeof line - 2;
    line[len++] = '\n';
    line[len] = '\0';
    fputs(line, stdout);
    ring_put(line, len);
}

size_t log_read(char *out, size_t cap) {
    size_t n = used < cap ? used : cap;
    size_t start = (head + LOG_SIZE - used) % LOG_SIZE;
    // When the caller's buffer is smaller, keep the newest part.
    start = (start + (used - n)) % LOG_SIZE;
    for (size_t i = 0; i < n; i++) out[i] = ring[(start + i) % LOG_SIZE];
    return n;
}

void log_clear(void) {
    head = 0;
    used = 0;
}
