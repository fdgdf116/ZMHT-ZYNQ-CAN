/*
 * 发现服务实现：返回当前地址和设备标识，按既有规则控制可选公告。
 * Discovery implementation: report addresses/identity and gate optional announcements.
 * 设备发现不是身份认证，也不负责配置IP或传输升级文件。
 * Discovery is not authentication, IP configuration or firmware transport.
 */
#include "net_discovery.h"
#include "net_protocol.h"
#include "upgrade/upgrade_network.h"
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define DISCOVERY_MAGIC 0x5a4d4854U
static pthread_mutex_t discovery_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_t discovery_thread;
static int discovery_fd = -1, controllers, active;
static net_discovery_config discovery_config;

static int decode_id(const char *text, uint8_t id[16])
{
    unsigned count = 0;
    while (*text && count < 16) {
        if (*text == '-') { ++text; continue; }
        unsigned byte; int consumed = 0;
        if (sscanf(text, "%2x%n", &byte, &consumed) != 1 || consumed != 2) return -1;
        id[count++] = (uint8_t)byte; text += 2;
    }
    return count == 16 ? 0 : -1;
}

int net_discovery_read_identity(uint8_t device[16], uint8_t boot[16])
{
    char text[80];
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "r");
    if (!f) return -1;
    int ok = fgets(text, sizeof(text), f) && decode_id(text, boot) == 0;
    fclose(f); if (!ok) return -1;
    f = fopen("/etc/zmht-device-id", "r");
    if (f) {
        ok = fgets(text, sizeof(text), f) && decode_id(text, device) == 0;
        fclose(f); return ok ? 0 : -1;
    }
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces)) return -1;
    ok = 0;
    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_PACKET ||
            (i->ifa_flags & IFF_LOOPBACK)) continue;
        struct sockaddr_ll *link = (struct sockaddr_ll *)i->ifa_addr;
        if (link->sll_halen != 6) continue;
        memset(device, 0, 16); memcpy(device, "ZMHT-MAC", 8);
        memcpy(device+10, link->sll_addr, 6); ok = 1;
        if (!strcmp(i->ifa_name, "eth0")) break;
    }
    freeifaddrs(interfaces);
    return ok ? 0 : -1;
}

size_t net_discovery_encode(const net_discovery_config *c, const uint8_t *q,
    size_t length, uint32_t address, uint32_t mask, uint8_t response[NET_DISCOVERY_RESPONSE_SIZE])
{
    if (!c || !q || length != 12 || net_read_u32(q) != DISCOVERY_MAGIC ||
        net_read_u16(q+4) != 1 || net_read_u16(q+6) != 1) return 0;
    memset(response, 0, NET_DISCOVERY_RESPONSE_SIZE);
    net_write_u32(response, DISCOVERY_MAGIC); net_write_u16(response+4, 1);
    net_write_u16(response+6, 2); memcpy(response+8, q+8, 4);
    memcpy(response+12, c->device_id, 16);
    snprintf((char *)response+28, 32, "%s", c->model ? c->model : "ZMHT-ZYNQ-CAN");
    snprintf((char *)response+60, 16, "%s", c->software_version ? c->software_version : "unknown");
    net_write_u32(response+76, address); net_write_u32(response+80, mask);
    net_write_u16(response+84, UPGRADE_COMMAND_PORT); net_write_u16(response+86, UPGRADE_RESPONSE_PORT);
    net_write_u16(response+88, UPGRADE_EVENT_PORT); net_write_u16(response+90, UPGRADE_RESERVED_PORT);
    net_write_u32(response+92, c->state ? c->state(c->context) : 0);
    net_write_u32(response+96, (c->upgrade_supported ? 1U : 0U) | (c->announce ? 2U : 0U));
    memcpy(response+100, c->boot_id, 16);
    return NET_DISCOVERY_RESPONSE_SIZE;
}

static void send_on_interface(int fd, const struct sockaddr_in *peer, unsigned index,
                               uint32_t address, uint32_t mask, const uint8_t query[12], int announce)
{
    uint8_t response[NET_DISCOVERY_RESPONSE_SIZE];
    size_t size = net_discovery_encode(&discovery_config, query, 12, address, mask, response);
    if (!size) return;
    if (announce) { net_write_u16(response+6, 3); net_write_u32(response+8, 0); }
    char control[CMSG_SPACE(sizeof(struct in_pktinfo))] = {0};
    struct iovec io = {response, size};
    struct msghdr msg = {0};
    msg.msg_name = (void *)peer; msg.msg_namelen = sizeof(*peer);
    msg.msg_iov = &io; msg.msg_iovlen = 1;
    msg.msg_control = control; msg.msg_controllen = sizeof(control);
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    header->cmsg_level = IPPROTO_IP; header->cmsg_type = IP_PKTINFO;
    header->cmsg_len = CMSG_LEN(sizeof(struct in_pktinfo));
    struct in_pktinfo *info = (struct in_pktinfo *)CMSG_DATA(header);
    info->ipi_ifindex = (int)index; info->ipi_spec_dst.s_addr = htonl(address);
    sendmsg(fd, &msg, MSG_NOSIGNAL);
}

static void configure_groups(int fd)
{
    struct ifaddrs *interfaces;
    if (getifaddrs(&interfaces)) return;
    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
        if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET ||
            !(i->ifa_flags & IFF_UP) || !(i->ifa_flags & IFF_MULTICAST)) continue;
        struct ip_mreq membership;
        inet_pton(AF_INET, NET_DISCOVERY_GROUP, &membership.imr_multiaddr);
        membership.imr_interface = ((struct sockaddr_in *)i->ifa_addr)->sin_addr;
        setsockopt(fd, IPPROTO_IP, IP_ADD_MEMBERSHIP, &membership, sizeof(membership));
    }
    freeifaddrs(interfaces);
}

static void *net_discovery_run(void *unused)
{
    (void)unused;
    time_t last_announcement = 0, rate_second = 0;
    unsigned responses = 0;
    for (;;) {
        pthread_mutex_lock(&discovery_mutex);
        int running = active, announce = discovery_config.announce && controllers == 0;
        pthread_mutex_unlock(&discovery_mutex);
        if (!running) break;
        struct pollfd pfd = {discovery_fd, POLLIN, 0};
        int ready = poll(&pfd, 1, 250);
        time_t now = time(NULL);
        if (now != rate_second) { rate_second = now; responses = 0; }
        if (ready > 0 && (pfd.revents & POLLIN) && responses < 20) {
            uint8_t query[64]; char control[128];
            struct sockaddr_in peer = {0};
            struct iovec io = {query, sizeof(query)};
            struct msghdr msg = {0};
            msg.msg_name = &peer; msg.msg_namelen = sizeof(peer);
            msg.msg_iov = &io; msg.msg_iovlen = 1;
            msg.msg_control = control; msg.msg_controllen = sizeof(control);
            ssize_t n = recvmsg(discovery_fd, &msg, 0);
            unsigned index = 0;
            for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg,h))
                if (h->cmsg_level == IPPROTO_IP && h->cmsg_type == IP_PKTINFO)
                    index = (unsigned)((struct in_pktinfo *)CMSG_DATA(h))->ipi_ifindex;
            if (n == 12 && peer.sin_family == AF_INET && !(msg.msg_flags & MSG_TRUNC)) {
                struct ifaddrs *interfaces;
                if (!getifaddrs(&interfaces)) {
                    for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
                        if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET ||
                            if_nametoindex(i->ifa_name) != index) continue;
                        uint32_t address = ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr);
                        uint32_t mask = ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr);
                        send_on_interface(discovery_fd, &peer, index, address, mask, query, 0);
                        ++responses; break;
                    }
                    freeifaddrs(interfaces);
                }
            }
        }
        if (announce && now-last_announcement >= 5) {
            last_announcement = now;
            uint8_t query[12] = {0}; net_write_u32(query, DISCOVERY_MAGIC);
            net_write_u16(query+4, 1); net_write_u16(query+6, 1);
            struct sockaddr_in peer = {.sin_family=AF_INET, .sin_port=htons(NET_DISCOVERY_PORT)};
            inet_pton(AF_INET, NET_DISCOVERY_GROUP, &peer.sin_addr);
            struct ifaddrs *interfaces;
            if (!getifaddrs(&interfaces)) {
                for (struct ifaddrs *i = interfaces; i; i = i->ifa_next) {
                    if (!i->ifa_addr || !i->ifa_netmask || i->ifa_addr->sa_family != AF_INET ||
                        !(i->ifa_flags & IFF_UP) || (i->ifa_flags & IFF_LOOPBACK)) continue;
                    send_on_interface(discovery_fd, &peer, if_nametoindex(i->ifa_name),
                        ntohl(((struct sockaddr_in *)i->ifa_addr)->sin_addr.s_addr),
                        ntohl(((struct sockaddr_in *)i->ifa_netmask)->sin_addr.s_addr), query, 1);
                }
                freeifaddrs(interfaces);
            }
        }
    }
    return NULL;
}

int net_discovery_start(const net_discovery_config *config)
{
    if (!config || discovery_fd >= 0) return -1;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    int one = 1; unsigned char ttl = 1;
    setsockopt(fd, IPPROTO_IP, IP_PKTINFO, &one, sizeof(one));
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, &ttl, sizeof(ttl));
    struct sockaddr_in address = {.sin_family=AF_INET, .sin_port=htons(NET_DISCOVERY_PORT)};
    if (bind(fd, (struct sockaddr *)&address, sizeof(address))) { close(fd); return -1; }
    discovery_config = *config; discovery_fd = fd; controllers = 0; active = 1;
    configure_groups(fd);
    if (pthread_create(&discovery_thread, NULL, net_discovery_run, NULL)) {
        active = 0; close(fd); discovery_fd = -1; return -1;
    }
    return 0;
}

void net_discovery_stop(void)
{
    if (discovery_fd < 0) return;
    pthread_mutex_lock(&discovery_mutex); active = 0; pthread_mutex_unlock(&discovery_mutex);
    pthread_join(discovery_thread, NULL); close(discovery_fd); discovery_fd = -1;
}

void net_discovery_controller_change(int delta)
{
    pthread_mutex_lock(&discovery_mutex);
    controllers += delta; if (controllers < 0) controllers = 0;
    pthread_mutex_unlock(&discovery_mutex);
}
