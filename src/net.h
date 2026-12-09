#ifndef PAD_NET_H
#define PAD_NET_H

#include <stdbool.h>
#include <stddef.h>

#define PAD_TCP_PORT 3600   // text commands, one per line
#define PAD_UDP_PORT 3601   // discovery: "xbox360-pad?" -> "xbox360-pad <ip> <version>"

void net_init(void);
void net_task(void);
bool net_up(void);
const char *net_ip(void);

// Sends one reply line to a TCP client (used for replies that come later, e.g. after an update).
void net_send_line(int client, const char *line);

// Runs one command line from TCP client `client` (0..3); writes the reply (no trailing newline) into out.
void command_run(int client, char *line, char *out, size_t cap);

#endif
