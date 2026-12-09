// Firmware update over Wi-Fi, no separate bootloader.
//
// `ota <size> <crc32>` on the command connection switches that client to binary mode: the next
// <size> bytes (the .bin image) are written to the upper half of the flash (staging). Once all are
// in, the staged image is checked (CRC-32, same boot2 as the running one, a vector table pointing
// into RAM / flash, the "xbox360-pad" marker), the client gets "ok ...", and a routine running
// from RAM with interrupts off copies the staging area over the running firmware, then resets.
//
// The only unsafe window is that final copy (~2 s): a power loss there leaves a broken firmware,
// which BOOTSEL + copying the .uf2 still recovers (the RP2040 boot ROM cannot be erased).

#include "ota.h"

#include <stdio.h>
#include <string.h>

#include "hardware/flash.h"
#include "hardware/structs/scb.h"
#include "hardware/sync.h"
#include "pico/time.h"

#include "log.h"

#define APP_MAX (PICO_FLASH_SIZE_BYTES / 2)  // running firmware: lower half
#define STAGE_OFFSET APP_MAX                 // staging: upper half
#define BOOT2_SIZE 256

typedef enum { OTA_IDLE, OTA_RECEIVING, OTA_VERIFY, OTA_APPLY } ota_state_t;

static ota_state_t state = OTA_IDLE;
static int owner = -1;
static uint32_t total, received, expect_crc;
static uint8_t page[FLASH_PAGE_SIZE];
static uint32_t page_len;
static absolute_time_t apply_at;
static void (*reply_fn)(int client, const char *line);

static const uint8_t *staged(void) { return (const uint8_t *)(XIP_BASE + STAGE_OFFSET); }

static uint32_t crc32_update(uint32_t crc, const uint8_t *p, size_t n) {
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
    }
    return ~crc;
}

static void flush_page(void) {
    if (!page_len) return;
    uint32_t off = STAGE_OFFSET + received - page_len;  // page start inside the image
    memset(page + page_len, 0xFF, FLASH_PAGE_SIZE - page_len);
    if (off % FLASH_SECTOR_SIZE == 0) {
        uint32_t irq = save_and_disable_interrupts();
        flash_range_erase(off, FLASH_SECTOR_SIZE);
        restore_interrupts(irq);
    }
    uint32_t irq = save_and_disable_interrupts();
    flash_range_program(off, page, FLASH_PAGE_SIZE);
    restore_interrupts(irq);
    page_len = 0;
}

const char *ota_begin(int client, uint32_t size, uint32_t crc, void (*reply)(int, const char *)) {
    if (state != OTA_IDLE) return "an update is already running";
    if (size < 4096 || size > APP_MAX) return "bad size";
    owner = client;
    total = size;
    expect_crc = crc;
    received = 0;
    page_len = 0;
    reply_fn = reply;
    state = OTA_RECEIVING;
    log_printf("ota: receiving %lu bytes", (unsigned long)size);
    return NULL;
}

int ota_client(void) { return state == OTA_RECEIVING ? owner : -1; }

size_t ota_feed(const uint8_t *data, size_t n) {
    if (state != OTA_RECEIVING) return 0;
    size_t used = 0;
    while (used < n && received < total) {
        page[page_len++] = data[used++];
        received++;
        if (page_len == FLASH_PAGE_SIZE) flush_page();
    }
    if (received == total) {
        flush_page();
        state = OTA_VERIFY;
    }
    return used;
}

void ota_client_gone(int client) {
    if (state == OTA_RECEIVING && client == owner) {
        log_printf("ota: client left after %lu/%lu bytes, update dropped", (unsigned long)received,
                   (unsigned long)total);
        state = OTA_IDLE;
        owner = -1;
    }
}

static const char *verify(void) {
    const uint8_t *img = staged();
    if (crc32_update(0, img, total) != expect_crc) return "CRC mismatch (transfer corrupted)";
    // Same second-stage bootloader as the running firmware (same board / flash chip).
    if (memcmp(img, (const void *)XIP_BASE, BOOT2_SIZE) != 0) return "boot2 differs from the running firmware";
    // Vector table after boot2: initial SP in RAM, reset handler in the image.
    uint32_t sp, reset;
    memcpy(&sp, img + BOOT2_SIZE, 4);
    memcpy(&reset, img + BOOT2_SIZE + 4, 4);
    if (sp < SRAM_BASE || sp > SRAM_END) return "no vector table (initial SP not in RAM)";
    if (reset < XIP_BASE + BOOT2_SIZE || reset >= XIP_BASE + total) return "no vector table (reset outside image)";
    static const char marker[] = "xbox360-pad";
    for (uint32_t i = 0; i + sizeof marker - 1 <= total; i++)
        if (img[i] == 'x' && memcmp(img + i, marker, sizeof marker - 1) == 0) return NULL;
    return "not an xbox360-pad firmware";
}

// Runs entirely from RAM: once the first sector is erased, nothing in flash may execute.
static void __no_inline_not_in_flash_func(copy_and_reset)(uint32_t size) {
    static uint8_t buf[FLASH_SECTOR_SIZE];
    save_and_disable_interrupts();
    for (uint32_t off = 0; off < size; off += FLASH_SECTOR_SIZE) {
        const volatile uint8_t *src = (const volatile uint8_t *)(XIP_BASE + STAGE_OFFSET + off);
        for (uint32_t i = 0; i < FLASH_SECTOR_SIZE; i++) buf[i] = src[i];
        flash_range_erase(off, FLASH_SECTOR_SIZE);
        flash_range_program(off, buf, FLASH_SECTOR_SIZE);
    }
    scb_hw->aircr = (0x5FAu << M0PLUS_AIRCR_VECTKEY_LSB) | M0PLUS_AIRCR_SYSRESETREQ_BITS;
    for (;;) __asm volatile("nop");
}

void ota_task(void) {
    if (state == OTA_VERIFY) {
        const char *err = verify();
        char line[96];
        if (err) {
            log_printf("ota: rejected: %s", err);
            snprintf(line, sizeof line, "err ota rejected: %s", err);
            state = OTA_IDLE;
        } else {
            log_printf("ota: %lu bytes verified, installing", (unsigned long)total);
            snprintf(line, sizeof line, "ok ota verified %lu bytes, installing and rebooting", (unsigned long)total);
            state = OTA_APPLY;
            apply_at = make_timeout_time_ms(300);  // let the reply leave
        }
        if (reply_fn) reply_fn(owner, line);
        if (state == OTA_IDLE) owner = -1;
    } else if (state == OTA_APPLY && absolute_time_diff_us(get_absolute_time(), apply_at) <= 0) {
        copy_and_reset(total);
    }
}

bool ota_busy(void) { return state != OTA_IDLE; }
