// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Chalid Raqami
#define FERRARI_BT_SOCKET "/tmp/rm-bt-vendor-retry.sock"
#define FERRARI_BT_CONNECT_ATTEMPTS 30
#define FERRARI_BT_CONNECT_DELAY_NS 10000000L

#include "../../android/vendor/remarkable/ferrari/bluetooth/bt_vendor_ferrari.c"

#include <signal.h>
#include <stdlib.h>
#include <sys/wait.h>

static void sleep_ms(long milliseconds) {
    struct timespec delay = {.tv_sec = milliseconds / 1000,
                             .tv_nsec = (milliseconds % 1000) * 1000000L};
    while (nanosleep(&delay, &delay) < 0 && errno == EINTR) {}
}

static int delayed_server(void) {
    struct sockaddr_un address;
    int server;
    int client;
    char byte;

    sleep_ms(80);
    server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0) return 10;
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    strncpy(address.sun_path, FERRARI_BT_SOCKET, sizeof(address.sun_path) - 1);
    unlink(FERRARI_BT_SOCKET);
    if (bind(server, (const struct sockaddr*)&address, sizeof(address)) < 0 ||
        listen(server, 1) < 0)
        return 11;
    client = accept(server, NULL, NULL);
    if (client < 0) return 12;
    if (read(client, &byte, 1) != 1 || byte != 'x') return 13;
    close(client);
    close(server);
    unlink(FERRARI_BT_SOCKET);
    return 0;
}

int main(void) {
    int status = 0;
    int fd;
    pid_t child;

    unlink(FERRARI_BT_SOCKET);
    child = fork();
    if (child < 0) return 2;
    if (child == 0) _exit(delayed_server());

    fd = open_transport();
    if (fd < 0) {
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return 3;
    }
    if (write(fd, "x", 1) != 1) {
        close(fd);
        kill(child, SIGKILL);
        waitpid(child, NULL, 0);
        return 4;
    }
    close(fd);
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) ||
        WEXITSTATUS(status) != 0)
        return 5;

    // A bridge that never appears must still return within the bounded retry
    // rather than consuming StackManager's entire startup deadline.
    unlink(FERRARI_BT_SOCKET);
    fd = open_transport();
    if (fd >= 0) {
        close(fd);
        return 6;
    }
    return 0;
}
