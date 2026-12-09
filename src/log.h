#ifndef PAD_LOG_H
#define PAD_LOG_H

#include <stddef.h>

// Log lines go to UART0 and to a ring buffer the `log` network command returns:
// USB is taken by the console, so there is no USB serial console.
void log_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Copies the buffered log (oldest first) into out; returns the length written.
size_t log_read(char *out, size_t cap);
void log_clear(void);

#endif
