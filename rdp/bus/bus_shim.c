/* The socket of D-Bus, with the descriptors that come along, and a set of descriptors to wait on as if it
 * were one. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum { MOST_FILES = 16 };

/* A path that begins with a zero is a name without a file. */
int32_t rb_connect(const uint8_t *path, size_t n) {
    struct sockaddr_un to = {.sun_family = AF_UNIX};
    if (n == 0 || n >= sizeof to.sun_path) return -1;
    memcpy(to.sun_path, path, n);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    socklen_t length = (socklen_t)(offsetof(struct sockaddr_un, sun_path) + n + (path[0] != 0));
    if (connect(fd, (struct sockaddr *)&to, length) == 0) return fd;
    close(fd);
    return -1;
}

void rb_close(int32_t fd) { close(fd); }

/* Sends all of it, or returns -1. The bus always reads, so this does not wait for the program that it is for. */
int32_t rb_send(int32_t fd, const uint8_t *data, size_t n) {
    while (n > 0) {
        ssize_t sent = send(fd, data, n, MSG_NOSIGNAL);
        if (sent < 0 && errno == EINTR) continue;
        if (sent <= 0) return -1;
        data += sent;
        n -= (size_t)sent;
    }
    return 0;
}

/* Reads what is there. Returns the number of bytes, 0 if there is nothing now, and -1 at the end. The
 * descriptors go to `files`, and the first number in `count` says how many they are. */
int64_t rb_receive(int32_t fd, uint8_t *out, size_t n, int32_t *files, size_t most, uint32_t *count, size_t counts) {
    union { struct cmsghdr head; char room[CMSG_SPACE(MOST_FILES * sizeof(int))]; } control;
    struct iovec data = {.iov_base = out, .iov_len = n};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.room, .msg_controllen = sizeof control.room};
    if (counts < 1 || most < MOST_FILES) return -1;
    count[0] = 0;
    ssize_t got;
    while ((got = recvmsg(fd, &message, MSG_CMSG_CLOEXEC | MSG_DONTWAIT)) < 0 && errno == EINTR) {}
    if (got < 0) return errno == EAGAIN ? 0 : -1;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&message); c; c = CMSG_NXTHDR(&message, c)) {
        if (c->cmsg_level != SOL_SOCKET || c->cmsg_type != SCM_RIGHTS || c->cmsg_len < CMSG_LEN(0)) continue;
        size_t here = (c->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < here; i++) {
            int file;
            memcpy(&file, CMSG_DATA(c) + i * sizeof file, sizeof file);
            if (got > 0 && count[0] < most) files[count[0]++] = file;
            else close(file);
        }
    }
    return got == 0 ? -1 : got;
}

/* Waits until there is something to read. Returns 0 if there was nothing in time. */
int32_t rb_wait(int32_t fd, int32_t ms) {
    struct pollfd one = {.fd = fd, .events = POLLIN};
    int n;
    while ((n = poll(&one, 1, ms)) < 0 && errno == EINTR) {}
    return n > 0;
}

int32_t rb_group(void) { return epoll_create1(EPOLL_CLOEXEC); }

/* Adds a descriptor to a group, which can then be read whenever one of its members can. A member leaves when it
 * is closed. */
int32_t rb_join(int32_t group, int32_t fd, int32_t to_write) {
    struct epoll_event event = {.events = to_write ? EPOLLOUT : EPOLLIN, .data.fd = fd};
    return epoll_ctl(group, EPOLL_CTL_ADD, fd, &event);
}

/* Makes a descriptor fit for the two below. */
int32_t rb_prepare(int32_t fd) {
    int flags = fcntl(fd, F_GETFL);
    return flags < 0 ? -1 : fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

/* Both return the number of bytes, -2 if they would have to wait, and -1 if the pipe is broken. */
int64_t rb_read(int32_t fd, uint8_t *out, size_t n) {
    ssize_t got;
    while ((got = read(fd, out, n)) < 0 && errno == EINTR) {}
    return got >= 0 ? got : errno == EAGAIN ? -2 : -1;
}

int64_t rb_write(int32_t fd, const uint8_t *data, size_t n) {
    ssize_t sent;
    while ((sent = write(fd, data, n)) < 0 && errno == EINTR) {}
    return sent >= 0 ? sent : errno == EAGAIN ? -2 : -1;
}
