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

#define CMD_LINE_MAX 160
#define REPLY_MAX 4400
#define RETRY_MS 10000

static bool up;
static char ip_str[16] = "0.0.0.0";
static absolute_time_t next_try;
static bool connecting;

static struct tcp_pcb *listener;
static struct tcp_pcb *client;
static char line[CMD_LINE_MAX];
static size_t line_len;
static bool line_overflow;
static char reply[REPLY_MAX];

static struct udp_pcb *discovery;

bool net_up(void) { return up; }
const char *net_ip(void) { return ip_str; }

void client_disconnected(void);  // main.c: releases what the client left held

// ---------------------------------------------------------------------------
// TCP

static void client_close(void) {
    if (!client) return;
    tcp_arg(client, NULL);
    tcp_recv(client, NULL);
    tcp_err(client, NULL);
    if (tcp_close(client) != ERR_OK) tcp_abort(client);
    client = NULL;
    client_disconnected();
}

static void client_send(const char *s, size_t n) {
    if (!client) return;
    // Send what fits; replies are small except `log`, which fits TCP_SND_BUF.
    size_t room = tcp_sndbuf(client);
    if (n > room) n = room;
    tcp_write(client, s, (u16_t)n, TCP_WRITE_FLAG_COPY);
    tcp_output(client);
}

static void handle_line(void) {
    line[line_len] = '\0';
    if (line_overflow) {
        snprintf(reply, sizeof reply, "err line too long");
    } else {
        // Trim CR and spaces.
        while (line_len && (line[line_len - 1] == '\r' || line[line_len - 1] == ' ')) line[--line_len] = '\0';
        if (!line_len) return;
        command_run(line, reply, sizeof reply - 1);
    }
    size_t n = strlen(reply);
    reply[n++] = '\n';
    client_send(reply, n);
}

static err_t on_recv(void *arg, struct tcp_pcb *pcb, struct pbuf *p, err_t err) {
    (void)arg;
    (void)err;
    if (!p) {  // remote closed
        if (pcb == client) client_close();
        return ERR_OK;
    }
    for (struct pbuf *q = p; q; q = q->next) {
        const char *d = q->payload;
        for (u16_t i = 0; i < q->len; i++) {
            if (d[i] == '\n') {
                handle_line();
                line_len = 0;
                line_overflow = false;
            } else if (line_len < CMD_LINE_MAX - 1) {
                line[line_len++] = d[i];
            } else {
                line_overflow = true;
            }
        }
    }
    tcp_recved(pcb, p->tot_len);
    pbuf_free(p);
    return ERR_OK;
}

static void on_err(void *arg, err_t err) {
    (void)arg;
    log_printf("tcp: client error %d", err);
    client = NULL;  // the pcb is already freed by lwIP
    client_disconnected();
}

static err_t on_accept(void *arg, struct tcp_pcb *pcb, err_t err) {
    (void)arg;
    if (err != ERR_OK || !pcb) return ERR_VAL;
    if (client) {  // newest client wins: an old one may be a dead connection
        log_printf("tcp: replacing previous client");
        client_close();
    }
    client = pcb;
    line_len = 0;
    line_overflow = false;
    tcp_nagle_disable(pcb);
    tcp_recv(pcb, on_recv);
    tcp_err(pcb, on_err);
    log_printf("tcp: client %s", ipaddr_ntoa(&pcb->remote_ip));
    return ERR_OK;
}

static void tcp_start(void) {
    struct tcp_pcb *pcb = tcp_new_ip_type(IPADDR_TYPE_ANY);
    if (!pcb || tcp_bind(pcb, IP_ANY_TYPE, PAD_TCP_PORT) != ERR_OK) {
        log_printf("tcp: bind failed");
        return;
    }
    listener = tcp_listen_with_backlog(pcb, 1);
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
