/* A listener's port is its own (sock_reuse_listen_addr, os_interop.h).
 *
 * Runs on Windows too: Winsock's SO_REUSEADDR lets a second program bind a
 * port that is being listened on, so it must stay off there.
 *
 * Copyright (C) 2026 Rhizomatica
 * SPDX-License-Identifier: GPL-3.0-or-later
 */
#include <string.h>
#if !defined(_WIN32)
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "os_interop.h"
#include "unity.h"

void setUp(void) {}
void tearDown(void) {}

/* Listen as Mercury does, on *port (0: any, and *port says which).
 * Returns the socket, or -1 if the port was refused. */
static int listen_on(int *port)
{
    struct sockaddr_in addr;
    socklen_t len = sizeof(addr);
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0);

    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, sock_reuse_listen_addr(fd));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons((uint16_t)*port);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 1) != 0)
    {
        SOCK_CLOSE(fd);
        return -1;
    }
    TEST_ASSERT_EQUAL_INT(0, getsockname(fd, (struct sockaddr *)&addr, &len));
    *port = ntohs(addr.sin_port);
    return fd;
}

void test_the_option_is_off_on_windows_only(void)
{
    int fd = (int)socket(AF_INET, SOCK_STREAM, 0), on = -1;
    socklen_t len = sizeof(on);

    TEST_ASSERT_TRUE(fd >= 0);
    TEST_ASSERT_EQUAL_INT(0, sock_reuse_listen_addr(fd));
    TEST_ASSERT_EQUAL_INT(0, getsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (char *)&on, &len));
#if defined(_WIN32)
    TEST_ASSERT_EQUAL_INT(0, on);
#else
    TEST_ASSERT_NOT_EQUAL_INT(0, on);
#endif
    SOCK_CLOSE(fd);
}

void test_a_port_listened_on_is_refused(void)
{
    int port = 0, first = listen_on(&port);

    TEST_ASSERT_TRUE(first >= 0);
    TEST_ASSERT_EQUAL_INT(-1, listen_on(&port));
    SOCK_CLOSE(first);
}

/* Mercury restarted with a host connected: its end closed first, so the old
 * connection waits in TIME_WAIT on the port, which must be free all the same. */
void test_a_restart_gets_its_port_back(void)
{
    struct sockaddr_in addr;
    char byte;
    int port = 0, first = listen_on(&port);
    int client = (int)socket(AF_INET, SOCK_STREAM, 0);

    TEST_ASSERT_TRUE(first >= 0);
    TEST_ASSERT_TRUE(client >= 0);
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons((uint16_t)port);
    TEST_ASSERT_EQUAL_INT(0, connect(client, (struct sockaddr *)&addr, sizeof(addr)));
    int served = (int)accept(first, NULL, NULL);
    TEST_ASSERT_TRUE(served >= 0);
    SOCK_CLOSE(served);
    TEST_ASSERT_EQUAL_INT(0, (int)recv(client, &byte, 1, 0));
    SOCK_CLOSE(client);
    SOCK_CLOSE(first);

    int again = listen_on(&port);
    TEST_ASSERT_TRUE(again >= 0);
    SOCK_CLOSE(again);
}

int main(void)
{
#if defined(_WIN32)
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0)
        return 1;
#endif
    UNITY_BEGIN();
    RUN_TEST(test_the_option_is_off_on_windows_only);
    RUN_TEST(test_a_port_listened_on_is_refused);
    RUN_TEST(test_a_restart_gets_its_port_back);
    return UNITY_END();
}
