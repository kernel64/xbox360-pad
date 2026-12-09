#ifndef PAD_OTA_H
#define PAD_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Starts receiving a firmware image of `size` bytes on TCP client `client`; reply() sends the
// final "ok ..." / "err ..." line to that client. Returns NULL or an error message.
const char *ota_begin(int client, uint32_t size, uint32_t crc32, void (*reply)(int client, const char *line));

// Client whose bytes are firmware data, -1 when none.
int ota_client(void);

// Feeds received bytes; returns how many were used (the rest belongs to the command stream).
size_t ota_feed(const uint8_t *data, size_t n);

void ota_client_gone(int client);

// Verifies a complete image, replies, then installs it and resets (does not return).
void ota_task(void);

bool ota_busy(void);

#endif
