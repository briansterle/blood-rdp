/* What the system knows about a TCP connection. Trusted native code. */
#include <stddef.h>
#include <stdint.h>

#if defined(_WIN32)
/* On Windows, BorrowedFd.raw_fd() is an index into Blood's own table, not a SOCKET. */
void rl_expect_answers(int32_t fd, int32_t seconds) { (void)fd; (void)seconds; }
int32_t rl_way(int32_t fd, uint64_t *way, size_t count) {
    (void)fd, (void)way, (void)count;
    return -1;
}
uint64_t rl_origin(int32_t fd) { (void)fd; return 0; }
#else
#include <netinet/in.h>
#include <string.h>
#include <sys/socket.h>
#if defined(__linux__)
#include <linux/tcp.h>
#else
#include <netinet/tcp.h>
#endif

static void set(int fd, int level, int option, int value) { setsockopt(fd, level, option, &value, sizeof value); }

/* Ends the connection if the other end is silent for `seconds`. The system asks it when nothing else is
 * on the way. */
void rl_expect_answers(int32_t fd, int32_t seconds) {
    int pause = seconds / 4 > 0 ? seconds / 4 : 1;
#if defined(__APPLE__)
    set(fd, IPPROTO_TCP, TCP_KEEPALIVE, pause);
    set(fd, IPPROTO_TCP, TCP_RXT_CONNDROPTIME, seconds);
#else
    set(fd, IPPROTO_TCP, TCP_KEEPIDLE, pause);
    set(fd, IPPROTO_TCP, TCP_USER_TIMEOUT, seconds * 1000);
#endif
    set(fd, IPPROTO_TCP, TCP_KEEPINTVL, pause);
    set(fd, IPPROTO_TCP, TCP_KEEPCNT, 3);
    set(fd, SOL_SOCKET, SO_KEEPALIVE, 1);
}

/* The address of the other end: all of an IPv4 address with a mark above it, or the network of an IPv6 address, where
 * everybody has as many as they like. 0 if there is none. */
uint64_t rl_origin(int32_t fd) {
    struct sockaddr_storage peer;
    socklen_t size = sizeof peer;
    memset(&peer, 0, sizeof peer);
    if (getpeername(fd, (struct sockaddr *)&peer, &size) != 0) return 0;
    const uint64_t mark = 0xFFFF00000000u;
    if (peer.ss_family == AF_INET) return mark | ntohl(((const struct sockaddr_in *)&peer)->sin_addr.s_addr);
    if (peer.ss_family != AF_INET6) return 0;
    const uint8_t *bytes = ((const struct sockaddr_in6 *)&peer)->sin6_addr.s6_addr;
    uint64_t halves[2] = {0, 0};
    for (int i = 0; i < 16; i++) halves[i / 8] = halves[i / 8] << 8 | bytes[i];
    return halves[0] == 0 && halves[1] >> 32 == 0xFFFF ? halves[1] : halves[0];
}

#if defined(__linux__)

/* Fills `way` with the bytes per second that the connection has lately carried, and by how many
 * microseconds a packet now takes longer than at best. Returns 0, or -1 if that is not known. */
int32_t rl_way(int32_t fd, uint64_t *way, size_t count) {
    struct tcp_info info;
    socklen_t size = sizeof info;
    memset(&info, 0, sizeof info);
    if (count != 2 || getsockopt(fd, IPPROTO_TCP, TCP_INFO, &info, &size) != 0) return -1;
    if (info.tcpi_delivery_rate == 0 || info.tcpi_rtt == 0) return -1;
    way[0] = info.tcpi_delivery_rate;
    way[1] = info.tcpi_rtt > info.tcpi_min_rtt ? info.tcpi_rtt - info.tcpi_min_rtt : 0;
    return 0;
}
#else
int32_t rl_way(int32_t fd, uint64_t *way, size_t count) {
    (void)fd, (void)way, (void)count;
    return -1;
}
#endif
#endif
