// Wi-Fi station, TCP command server and UDP discovery (lwIP raw API, poll mode:
// every callback runs from cyw43_arch_poll() in the main loop, no locking needed).

#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pico/cyw43_arch.h"
#include "lwip/tcp.h"
#include "lwip/udp.h"

#include "log.h"
#include "ota.h"

#define CMD_LINE_MAX 1024   // a `seq` line can be long
#define REPLY_MAX 4400
#define MAX_CLIENTS 4       // several PC tools / agent sessions at once
#define RETRY_MS 10000

static bool up;
static char ip_str[16] = "0.0.0.0";
static absolute_time_t next_try;
static bool connecting;

static struct tcp_pcb *listener;

typedef struct {
    struct tcp_pcb *pcb;     // NULL = free slot
    uint32_t last_ms;        // last activity, to replace the idlest when full
    size_t line_len;
    bool line_overflow;
    char line[CMD_LINE_MAX];
} client_t;

static client_t clients[MAX_CLIENTS];
static char reply[REPLY_MAX];

static struct udp_pcb *discovery;

bool net_up(void) { return up; }
const char *net_ip(void) { return ip_str; }

void client_disconnected(int id);  // main.c: releases what that client left held

static uint32_t now_ms(void) { return to_ms_since_boot(get_absolute_time()); }

// ---------------------------------------------------------------------------
// TCP

static void client_close(int id) {
    struct tcp_pcb *pcb = clients[id].pcb;
    if (!pcb) return;
    tcp_arg(pcb, NULL);
    tcp_recv(pcb, NULL);
    tcp_err(pcb, NULL);
    if (tcp_close(pcb) != ERR_OK) tcp_abort(pcb);
    clients[id].pcb = NULL;
    ota_client_gone(id);
    client_disconnected(id);
}

static void client_send(int id, const char *s, size_t n) {
    struct tcp_pcb *pcb = clients[id].pcb;
    if (!pcb) return;
    // Send what fits; replies are small except `log` / `rumble`, which fit TCP_SND_BUF.
    size_t room = tcp_sndbuf(pcb);
    if (n > room) n = room;
    tcp_write(pcb, s, (u16_t)n, TCP_WRITE_FLAG_COPY);
    tcp_output(pcb);
}

void net_send_line(int id, const char *line) {
    if (id < 0 || id >= MAX_CLIENTS) return;
    client_send(id, line, strlen(line));
    client_send(id, "\n", 1);
}

static void handle_line(int id) {
    client_t *c = &clients[id];
    c->line[c->line_len] = '\0';
    if (c->line_overflow) {
        snprintf(reply, sizeof reply, "err line too long");
    } else {
        // Trim CR and spaces.
        while (c->line_len && (c->line[c->line_len - 1] == '\r' || c->line[c->line_len - 1] == ' '))
            c->line[--c->line_len] = '\0';
        if (!c->line_len) return;
        command_run(id, c->line, reply, sizeof reply - 1);
    }
    size_t n = strlen(reply);
    reply[n++] = '\n';
    client_send(id, reply, n);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)err;
    int id = (int)(intptr_t)arg;
    if (!p) {  // remote closed
        if (clients[id].pcb == pcb) client_close(id);
        return ERR_OK;
    }
    client_t *c = &clients[id];
    c->last_ms = now_ms();
    for (struct pbuf *q = p; q; q = q->next) {
        const char *d = q->payload;
        for (u16_t i = 0; i < q->len; i++) {
            if (ota_client() == id) {  // firmware image bytes, not commands
                size_t used = ota_feed((const uint8_t *)d + i, q->len - i);
                if (!used) break;
                i = (u16_t)(i + used - 1);
                continue;
            }
            if (d[i] == '\n') {
                handle_line(id);
                if (!c->pcb) break;  // closed while handling (cannot happen today, but cheap)
                c->line_len = 0;
                c->line_overflow = false;
            } else if (c->line_len < CMD_LINE_MAX - 1) {
                c->line[c->line_len++] = d[i];
            } else {
                c->line_overflow = true;
            }
        }
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t err) {
    int id = (int)(intptr_t)arg;
    log_printf("tcp: client %d error %d", id, err);
    clients[id].pcb = NULL;  // the pcb is already freed by lwIP
    ota_client_gone(id);
    client_disconnected(id);
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    int id = -1;
    for (int i = 0; i < MAX_CLIENTS && id < 0; i++)
        if (!clients[i].pcb) id = i;
    if (id < 0) {  // full: replace the idlest, probably a dead connection
        id = 0;
        for (int i = 1; i < MAX_CLIENTS; i++)
            if ((int32_t)(clients[i].last_ms - clients[id].last_ms) < 0) id = i;
        log_printf("tcp: all slots busy, replacing client %d", id);
        client_close(id);
    }
    client_t *c = &clients[id];
    c->pcb = pcb;
    c->last_ms = now_ms();
    c->line_len = 0;
    c->line_overflow = false;
    tcp_nagle_disable(pcb);
    // Keep-alive: a PC that vanished (sleep, cable) frees its slot and its held inputs in ~16 s.
    ip_set_option(pcb, SOF_KEEPALIVE);
    pcb->keep_idle = 10000;
    pcb->keep_intvl = 2000;
    pcb->keep_cnt = 3;
    tcp_arg(pcb, (void *)(intptr_t)id);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    log_printf("tcp: client %d from %s", id, ipaddr_ntoa(&pcb->remote_ip));
    return ERR_OK;
}

static void tcp_start(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb || tcp_bind(pcb, IP_ANY_TYPE, PAD_TCP_PORT) != ERR_OK) {
        log_printf("tcp: bind failed");
        return;
    }
    listener = tcp_listen_with_backlog(pcb, MAX_CLIENTS);
    tcp_accept(listener, on_accept);
}

// ---------------------------------------------------------------------------
// UDP discovery

static void on_udp(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port) {
    (void)arg;
    char buf[32];
    u16_t n = pbuf_copy_partial(p, buf, sizeof buf - 1, 0);
    pbuf_free(p);
    buf[n] = '\0';
    if (strncmp(buf, "xbox360-pad?", 12) != 0) return;
    char msg[64];
    int len = snprintf(msg, sizeof msg, "xbox360-pad %s %s", ip_str, PAD_VERSION);
    struct pbuf *out = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    if (!out) return;
    memcpy(out->payload, msg, (size_t)len);
    udp_sendto(pcb, out, addr, port);
    pbuf_free(out);
}

static void udp_start(void) {
    discovery = udp_new_ip_type(IPADDR_TYPE_ANY);
    if (!discovery || udp_bind(discovery, IP_ANY_TYPE, PAD_UDP_PORT) != ERR_OK) {
        log_printf("udp: bind failed");
        return;
    }
    udp_recv(discovery, on_udp, NULL);
}

// ---------------------------------------------------------------------------
// Wi-Fi

void net_init(void) {
    cyw43_arch_enable_sta_mode();
    // No power save: commands must reach the pad within a few ms.
    cyw43_wifi_pm(&cyw43_state, CYW43_NONE_PM);
    tcp_start();
    udp_start();
    next_try = get_absolute_time();
}

void net_task(void) {
    if (!WIFI_SSID[0]) return;
    int link = cyw43_tcpip_link_status(&cyw43_state, CYW43_ITF_STA);
    bool now_up = link == CYW43_LINK_UP;
    if (now_up != up) {
        up = now_up;
        connecting = false;
        if (up) {
            snprintf(ip_str, sizeof ip_str, "%s", ip4addr_ntoa(netif_ip4_addr(&cyw43_state.netif[CYW43_ITF_STA])));
            log_printf("wifi: up, ip %s", ip_str);
        } else {
            log_printf("wifi: down");
            next_try = get_absolute_time();
        }
    }
    if (up) return;

    if (connecting && (link == CYW43_LINK_FAIL || link == CYW43_LINK_NONET || link == CYW43_LINK_BADAUTH)) {
        log_printf("wifi: connect failed (%d), retry in %d s", link, RETRY_MS / 1000);
        connecting = false;
        next_try = make_timeout_time_ms(RETRY_MS);
    }
    if (connecting && absolute_time_diff_us(next_try, get_absolute_time()) > 30 * 1000000LL) {
        log_printf("wifi: connect timeout, retrying");
        connecting = false;
    }
    if (!connecting && absolute_time_diff_us(get_absolute_time(), next_try) <= 0) {
        log_printf("wifi: connecting to %s", WIFI_SSID);
        cyw43_arch_wifi_connect_async(WIFI_SSID, WIFI_PASSWORD, CYW43_AUTH_WPA2_AES_PSK);
        connecting = true;
        next_try = get_absolute_time();
    }
}
