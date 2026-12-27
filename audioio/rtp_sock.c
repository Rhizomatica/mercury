/* Socket helpers shared by the RTP inputs.  See rtp_sock.h.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include "rtp_sock.h"

#ifndef _WIN32
#include <ifaddrs.h>
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>

bool rtp_iface_addr(const char *iface, struct in_addr *addr)
{
    struct ifaddrs *ifs = NULL;
    bool found = false;

    if (!strcmp(iface, "lo") || !strcmp(iface, "lo0"))
    {
        addr->s_addr = htonl(INADDR_LOOPBACK);
        return true;
    }
    if (getifaddrs(&ifs) != 0)
        return false;
    for (struct ifaddrs *i = ifs; i && !found; i = i->ifa_next)
        if (i->ifa_addr && i->ifa_addr->sa_family == AF_INET && !strcmp(i->ifa_name, iface))
        {
            *addr = ((struct sockaddr_in *) i->ifa_addr)->sin_addr;
            found = true;
        }
    freeifaddrs(ifs);
    return found;
}
#endif
