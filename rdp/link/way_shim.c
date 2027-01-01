/* What the system has measured on a TCP connection. Trusted native code. */
#include <stdint.h>
#include <string.h>

#if defined(__linux__)
#include <linux/tcp.h>
#include <netinet/in.h>
#include <sys/socket.h>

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
