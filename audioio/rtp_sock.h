/* Socket helpers shared by the RTP inputs: the -x rtp transport
 * (audioio.c) and the extra receiver for receive diversity (rx_extra.c).
 * POSIX only.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#ifndef RTP_SOCK_H_
#define RTP_SOCK_H_

#ifndef _WIN32
#include <netinet/in.h>
#include <stdbool.h>

/* IPv4 address of iface (lo -> 127.0.0.1).  struct ip_mreq and
 * IP_MULTICAST_IF take the interface by address, which unlike ip_mreqn's
 * ifindex works on Linux, macOS and the BSDs alike. */
bool rtp_iface_addr(const char *iface, struct in_addr *addr);
#endif

#endif /* RTP_SOCK_H_ */
