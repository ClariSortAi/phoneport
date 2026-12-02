/**
 *  Copyright (C) 2026  kgbook
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Lesser General Public
 *  License as published by the Free Software Foundation; either
 *  version 2.1 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Lesser General Public License for more details.
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef WIN32
#include <ifaddrs.h>
#include <net/if.h>
#endif

#include "compat.h"
#include "mdnsd.h"

#define MDNS_ADDR4 "224.0.0.251"
#define MDNS_ADDR6 "ff02::fb"
#define MDNS_PORT 5353
#define MDNS_MAX_PACKET 1500
#define MDNS_COMBINED_PACKET_MAX 1200
#define MDNS_TTL_HOST 120
#define MDNS_MAX_INTERFACES 32

/* How often the adapter list is compared with the one in use, and how long an
 * address-change event is left to settle before the groups are rejoined. */
#ifndef MDNS_INTERFACE_POLL_MS
#define MDNS_INTERFACE_POLL_MS 2000
#endif
#ifndef MDNS_CHANGE_SETTLE_MS
#define MDNS_CHANGE_SETTLE_MS 1000
#endif

#define DNS_TYPE_A 1
#define DNS_TYPE_AAAA 28
#define DNS_TYPE_PTR 12
#define DNS_TYPE_TXT 16
#define DNS_TYPE_SRV 33
#define DNS_TYPE_ANY 255
#define DNS_CLASS_IN 1
#define DNS_FLAG_RESPONSE 0x8000
#define DNS_FLAG_AUTHORITATIVE 0x0400
#define DNS_CACHE_FLUSH 0x8000
#define DNS_UNICAST_RESPONSE 0x8000

typedef struct {
    unsigned char bytes[MDNS_MAX_PACKET];
    size_t length;
} mdns_packet_t;

typedef enum {
    MDNS_FAMILY_IPV4,
    MDNS_FAMILY_IPV6
} mdns_family_t;

typedef struct {
    uint32_t addr;
    unsigned int index;
} mdns_interface_t;

struct mdnsd_s {
    char host_name[MDNSD_MAX_NAME];
    mdnsd_service_t airplay;
    mdnsd_service_t raop;

    uint32_t ipv4_addr;
    unsigned char ipv6_addr[16];
    unsigned int ipv6_scope_id;
    SOCKET sock_fd4;
    SOCKET sock_fd6;
    int running;
    thread_handle_t thread;
    mutex_handle_t mutex;
    /* Adapters whose mDNS group this socket has joined, and the list last seen
     * on the PC. They differ only when a join failed. */
    mdns_interface_t interfaces[MDNS_MAX_INTERFACES];
    int interface_count;
    mdns_interface_t seen[MDNS_MAX_INTERFACES];
    int seen_count;
    int join_incomplete;
    LPFN_WSARECVMSG recvmsg_fn;
    HANDLE change_handle;
    volatile LONG change_pending;
};

static int mdns_put_u8(mdns_packet_t *packet, unsigned int value)
{
    if (packet->length + 1 > sizeof(packet->bytes)) {
        return -1;
    }
    packet->bytes[packet->length++] = (unsigned char) value;
    return 0;
}

static int mdns_put_u16(mdns_packet_t *packet, unsigned int value)
{
    if (packet->length + 2 > sizeof(packet->bytes)) {
        return -1;
    }
    packet->bytes[packet->length++] = (unsigned char) ((value >> 8) & 0xff);
    packet->bytes[packet->length++] = (unsigned char) (value & 0xff);
    return 0;
}

static int mdns_put_u32(mdns_packet_t *packet, uint32_t value)
{
    if (packet->length + 4 > sizeof(packet->bytes)) {
        return -1;
    }
    packet->bytes[packet->length++] = (unsigned char) ((value >> 24) & 0xff);
    packet->bytes[packet->length++] = (unsigned char) ((value >> 16) & 0xff);
    packet->bytes[packet->length++] = (unsigned char) ((value >> 8) & 0xff);
    packet->bytes[packet->length++] = (unsigned char) (value & 0xff);
    return 0;
}

static int mdns_put_bytes(mdns_packet_t *packet, const void *bytes, size_t length)
{
    if (packet->length + length > sizeof(packet->bytes)) {
        return -1;
    }
    memcpy(packet->bytes + packet->length, bytes, length);
    packet->length += length;
    return 0;
}

static int mdns_put_name(mdns_packet_t *packet, const char *name)
{
    const char *label = name;

    while (label && *label) {
        const char *dot = strchr(label, '.');
        size_t length = dot ? (size_t) (dot - label) : strlen(label);

        if (length == 0 || length > 63 || mdns_put_u8(packet, (unsigned int) length)) {
            return -1;
        }
        if (mdns_put_bytes(packet, label, length)) {
            return -1;
        }
        if (!dot) {
            break;
        }
        label = dot + 1;
    }

    return mdns_put_u8(packet, 0);
}

static int mdns_begin_rr(mdns_packet_t *packet, const char *name, unsigned int type,
                         unsigned int cls, uint32_t ttl, size_t *rdlength_pos)
{
    if (mdns_put_name(packet, name) ||
        mdns_put_u16(packet, type) ||
        mdns_put_u16(packet, cls) ||
        mdns_put_u32(packet, ttl)) {
        return -1;
    }
    *rdlength_pos = packet->length;
    return mdns_put_u16(packet, 0);
}

static void mdns_end_rr(mdns_packet_t *packet, size_t rdlength_pos)
{
    size_t rdlength = packet->length - rdlength_pos - 2;
    packet->bytes[rdlength_pos] = (unsigned char) ((rdlength >> 8) & 0xff);
    packet->bytes[rdlength_pos + 1] = (unsigned char) (rdlength & 0xff);
}

static int mdns_add_ptr(mdns_packet_t *packet, const char *name, const char *ptr,
                        uint32_t ttl)
{
    size_t rdlength_pos;
    if (mdns_begin_rr(packet, name, DNS_TYPE_PTR, DNS_CLASS_IN, ttl, &rdlength_pos) ||
        mdns_put_name(packet, ptr)) {
        return -1;
    }
    mdns_end_rr(packet, rdlength_pos);
    return 0;
}

static int mdns_add_srv(mdns_packet_t *packet, const char *name, unsigned short port,
                        const char *target, uint32_t ttl)
{
    size_t rdlength_pos;
    if (mdns_begin_rr(packet, name, DNS_TYPE_SRV, DNS_CLASS_IN | DNS_CACHE_FLUSH,
                      ttl, &rdlength_pos) ||
        mdns_put_u16(packet, 0) ||
        mdns_put_u16(packet, 0) ||
        mdns_put_u16(packet, port) ||
        mdns_put_name(packet, target)) {
        return -1;
    }
    mdns_end_rr(packet, rdlength_pos);
    return 0;
}

static int mdns_add_txt(mdns_packet_t *packet, const char *name, const mdnsd_txt_t *txt,
                        uint32_t ttl)
{
    size_t rdlength_pos;
    if (mdns_begin_rr(packet, name, DNS_TYPE_TXT, DNS_CLASS_IN | DNS_CACHE_FLUSH,
                      ttl, &rdlength_pos) ||
        mdns_put_bytes(packet, txt->bytes, (size_t) txt->length)) {
        return -1;
    }
    mdns_end_rr(packet, rdlength_pos);
    return 0;
}

static int mdns_add_a(mdns_packet_t *packet, const char *name, uint32_t addr,
                      uint32_t ttl)
{
    size_t rdlength_pos;
    if (!addr) {
        return 0;
    }
    if (mdns_begin_rr(packet, name, DNS_TYPE_A, DNS_CLASS_IN | DNS_CACHE_FLUSH,
                      ttl, &rdlength_pos) ||
        mdns_put_bytes(packet, &addr, sizeof(addr))) {
        return -1;
    }
    mdns_end_rr(packet, rdlength_pos);
    return 0;
}

static int mdns_has_ipv6_addr(const unsigned char addr[16])
{
    static const unsigned char zero[16] = {0};
    return memcmp(addr, zero, sizeof(zero)) != 0;
}

static int mdns_add_aaaa(mdns_packet_t *packet, const char *name,
                         const unsigned char addr[16], uint32_t ttl)
{
    size_t rdlength_pos;

    if (!mdns_has_ipv6_addr(addr)) {
        return 0;
    }
    if (mdns_begin_rr(packet, name, DNS_TYPE_AAAA,
                      DNS_CLASS_IN | DNS_CACHE_FLUSH, ttl, &rdlength_pos) ||
        mdns_put_bytes(packet, addr, 16)) {
        return -1;
    }
    mdns_end_rr(packet, rdlength_pos);
    return 0;
}

static int mdns_add_host_records(mdnsd_t *mdnsd, mdns_packet_t *packet,
                                 uint32_t ttl, unsigned int *answers,
                                 mdns_family_t family)
{
    /*
     * Treat the IPv4 and IPv6 sockets as logical mDNS interfaces. This keeps
     * AirPlay clients from seeing cross-family host records in one response
     * and opening two TCP connections for the same service.
     */
    if (family == MDNS_FAMILY_IPV4) {
        if (mdns_add_a(packet, mdnsd->host_name, mdnsd->ipv4_addr, ttl)) {
            return -1;
        }
        if (mdnsd->ipv4_addr) {
            (*answers)++;
        }
    } else {
        if (mdns_add_aaaa(packet, mdnsd->host_name, mdnsd->ipv6_addr, ttl)) {
            return -1;
        }
        if (mdns_has_ipv6_addr(mdnsd->ipv6_addr)) {
            (*answers)++;
        }
    }

    return 0;
}

static uint16_t mdns_read_u16(const unsigned char *bytes)
{
    return (uint16_t) (((uint16_t) bytes[0] << 8) | bytes[1]);
}

static int mdns_read_name(const unsigned char *packet, size_t packet_len,
                          size_t *offset, char *name, size_t name_len)
{
    size_t pos = *offset;
    size_t out = 0;
    int jumped = 0;
    int jumps = 0;

    while (pos < packet_len) {
        unsigned int length = packet[pos++];

        if (length == 0) {
            if (!jumped) {
                *offset = pos;
            }
            if (out == 0) {
                if (name_len < 2) {
                    return -1;
                }
                name[out++] = '.';
            }
            name[out] = '\0';
            return 0;
        }

        if ((length & 0xc0) == 0xc0) {
            unsigned int ptr;
            if (pos >= packet_len || ++jumps > 16) {
                return -1;
            }
            ptr = ((length & 0x3f) << 8) | packet[pos++];
            if (ptr >= packet_len) {
                return -1;
            }
            if (!jumped) {
                *offset = pos;
            }
            pos = ptr;
            jumped = 1;
            continue;
        }

        if ((length & 0xc0) || pos + length > packet_len) {
            return -1;
        }
        if (out) {
            if (out + 1 >= name_len) {
                return -1;
            }
            name[out++] = '.';
        }
        if (out + length >= name_len) {
            return -1;
        }
        memcpy(name + out, packet + pos, length);
        out += length;
        pos += length;
    }

    return -1;
}

static int mdns_name_equals(const char *left, const char *right)
{
    while (*left && *right) {
        if (tolower((unsigned char) *left) != tolower((unsigned char) *right)) {
            return 0;
        }
        left++;
        right++;
    }
    return *left == '\0' && *right == '\0';
}

static int mdns_query_type_matches(uint16_t query_type, uint16_t record_type)
{
    return query_type == record_type || query_type == DNS_TYPE_ANY;
}

static int mdns_get_default_ipv6(unsigned char addr[16], unsigned int *scope_id)
{
#ifdef WIN32
    (void) addr;
    (void) scope_id;
    return 0;
#else
    struct ifaddrs *ifaddr = NULL;
    struct ifaddrs *ifa;
    int found = 0;

    memset(addr, 0, 16);
    *scope_id = 0;

    if (getifaddrs(&ifaddr) == -1) {
        return 0;
    }

    for (ifa = ifaddr; ifa; ifa = ifa->ifa_next) {
        struct sockaddr_in6 *sin6;
        unsigned char *bytes;

        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET6 ||
            !(ifa->ifa_flags & IFF_UP) ||
            !(ifa->ifa_flags & IFF_MULTICAST) ||
            (ifa->ifa_flags & IFF_LOOPBACK)) {
            continue;
        }

        sin6 = (struct sockaddr_in6 *) ifa->ifa_addr;
        bytes = sin6->sin6_addr.s6_addr;
        if (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr) ||
            IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) {
            continue;
        }

        if (!found || IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
            memcpy(addr, bytes, 16);
            *scope_id = sin6->sin6_scope_id;
            if (!*scope_id) {
                *scope_id = if_nametoindex(ifa->ifa_name);
            }
            found = 1;
            if (IN6_IS_ADDR_LINKLOCAL(&sin6->sin6_addr)) {
                break;
            }
        }
    }

    freeifaddrs(ifaddr);
    if (!*scope_id) {
        memset(addr, 0, 16);
        return 0;
    }
    return found;
#endif
}

/* One socket joins each physical LAN. IP_PKTINFO identifies the receiving LAN,
 * so each reply contains that LAN's address rather than an unrelated one.
 * Returns the number of usable adapters, or -1 when the list cannot be read. */
static int mdns_list_interfaces(mdns_interface_t *out, int max)
{
    int count = 0;
    ULONG size = 16384;
    IP_ADAPTER_ADDRESSES *adapters = malloc(size);
    if (!adapters) return -1;
    memset(out, 0, (size_t) max * sizeof(*out));
    ULONG rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                    GAA_FLAG_SKIP_DNS_SERVER, NULL, adapters, &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        free(adapters);
        adapters = malloc(size);
        if (!adapters) return -1;
        rc = GetAdaptersAddresses(AF_INET, GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST |
                                  GAA_FLAG_SKIP_DNS_SERVER, NULL, adapters, &size);
    }
    if (rc == ERROR_NO_DATA) {
        /* No adapter has an address yet, which is a valid, empty list. */
        free(adapters);
        return 0;
    }
    if (rc != NO_ERROR) {
        free(adapters);
        return -1;
    }
    for (IP_ADAPTER_ADDRESSES *a = adapters; a && count < max; a = a->Next) {
        if (a->OperStatus != IfOperStatusUp || a->IfIndex == 0 ||
            (a->IfType != IF_TYPE_ETHERNET_CSMACD && a->IfType != IF_TYPE_IEEE80211) ||
            (a->Flags & IP_ADAPTER_NO_MULTICAST) ||
            (a->Description && (wcsstr(a->Description, L"Hyper-V") || wcsstr(a->Description, L"Virtual")))) continue;
        for (IP_ADAPTER_UNICAST_ADDRESS *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            struct sockaddr_in *v4 = (struct sockaddr_in *)u->Address.lpSockaddr;
            uint32_t host = ntohl(v4->sin_addr.s_addr);
            if ((host & 0xffff0000u) == 0xa9fe0000u || !host) continue;
            out[count].addr = v4->sin_addr.s_addr;
            out[count].index = a->IfIndex;
            count++;
            break;
        }
    }
    free(adapters);
    return count;
}

/* Joins or leaves the mDNS group on one adapter. The adapter is named by its
 * index (0.0.0.<index>), which stays valid when its address changes. */
static int mdns_membership(SOCKET fd, unsigned int index, int join)
{
    struct ip_mreq mreq;
    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET, MDNS_ADDR4, &mreq.imr_multiaddr);
    mreq.imr_interface.s_addr = htonl(index);
    return setsockopt(fd, IPPROTO_IP, join ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP,
                      (const char *) &mreq, sizeof(mreq));
}

/* Replaces the joined adapters with `fresh`. Every old group is left first:
 * Windows refuses a second join on an adapter, and only a new join is certain
 * to be live after the adapter went away and came back. Mutex held. */
static void mdns_join_interfaces_locked(mdnsd_t *mdnsd, SOCKET fd,
                                        const mdns_interface_t *fresh, int count)
{
    int joined = 0;
    for (int i = 0; i < mdnsd->interface_count; i++) {
        /* Fails when the adapter is gone, which already ended the membership. */
        mdns_membership(fd, mdnsd->interfaces[i].index, 0);
    }
    for (int i = 0; i < count; i++) {
        if (mdns_membership(fd, fresh[i].index, 1) == 0) {
            mdnsd->interfaces[joined++] = fresh[i];
        }
    }
    mdnsd->interface_count = joined;
    mdnsd->ipv4_addr = joined ? mdnsd->interfaces[0].addr : 0;
    mdnsd->join_incomplete = (joined < count);
    memset(mdnsd->seen, 0, sizeof(mdnsd->seen));
    memcpy(mdnsd->seen, fresh, (size_t) count * sizeof(*fresh));
    mdnsd->seen_count = count;
}

static SOCKET mdns_open_socket4(mdnsd_t *mdnsd, int *error_out)
{
    SOCKET fd;
    int one = 1;
    unsigned char ttl = 255;
    unsigned char loop = 1;
    struct sockaddr_in addr;
    mdns_interface_t fresh[MDNS_MAX_INTERFACES];
    int count;

    *error_out = 0;
    fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        return INVALID_SOCKET;
    }

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *) &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (const char *) &one, sizeof(one));
#endif
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_TTL, (const char *) &ttl, sizeof(ttl));
    setsockopt(fd, IPPROTO_IP, IP_MULTICAST_LOOP, (const char *) &loop, sizeof(loop));

    if (setsockopt(fd, IPPROTO_IP, IP_PKTINFO, (const char *)&one, sizeof(one)) == SOCKET_ERROR) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        CLOSESOCKET(fd);
        return INVALID_SOCKET;
    }

    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(MDNS_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == SOCKET_ERROR) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        CLOSESOCKET(fd);
        return INVALID_SOCKET;
    }

    /* With no adapter up yet the socket still opens. The responder thread joins
     * each network when it appears, so the receiver need not be restarted. */
    count = mdns_list_interfaces(fresh, MDNS_MAX_INTERFACES);
    mdnsd->interface_count = 0;
    mdns_join_interfaces_locked(mdnsd, fd, fresh, count > 0 ? count : 0);

    return fd;
}

static SOCKET mdns_open_socket6(unsigned int scope_id, int *error_out)
{
    SOCKET fd;
    int one = 1;
    int hops = 255;
    unsigned int loop = 1;
    struct sockaddr_in6 addr;
    struct ipv6_mreq mreq;

    *error_out = 0;
    if (!scope_id) {
        *error_out = -1;
        return INVALID_SOCKET;
    }

    fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd == INVALID_SOCKET) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        return INVALID_SOCKET;
    }

    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *) &one, sizeof(one));
#ifdef SO_REUSEPORT
    setsockopt(fd, SOL_SOCKET, SO_REUSEPORT, (const char *) &one, sizeof(one));
#endif
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, (const char *) &one, sizeof(one));
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_HOPS, (const char *) &hops, sizeof(hops));
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_LOOP, (const char *) &loop, sizeof(loop));
    setsockopt(fd, IPPROTO_IPV6, IPV6_MULTICAST_IF, (const char *) &scope_id, sizeof(scope_id));

    memset(&addr, 0, sizeof(addr));
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(MDNS_PORT);
    addr.sin6_addr = in6addr_any;

    if (bind(fd, (struct sockaddr *) &addr, sizeof(addr)) == SOCKET_ERROR) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        CLOSESOCKET(fd);
        return INVALID_SOCKET;
    }

    memset(&mreq, 0, sizeof(mreq));
    inet_pton(AF_INET6, MDNS_ADDR6, &mreq.ipv6mr_multiaddr);
    mreq.ipv6mr_interface = scope_id;
    if (setsockopt(fd, IPPROTO_IPV6, IPV6_JOIN_GROUP,
                   (const char *) &mreq, sizeof(mreq)) == SOCKET_ERROR) {
        int err = SOCKET_GET_ERROR();
        *error_out = err ? -err : -1;
        CLOSESOCKET(fd);
        return INVALID_SOCKET;
    }

    return fd;
}

static int mdns_begin_response(mdns_packet_t *packet, size_t *count_pos)
{
    memset(packet, 0, sizeof(*packet));
    if (mdns_put_u16(packet, 0) ||
        mdns_put_u16(packet, DNS_FLAG_RESPONSE | DNS_FLAG_AUTHORITATIVE) ||
        mdns_put_u16(packet, 0)) {
        return -1;
    }
    *count_pos = packet->length;
    return mdns_put_u16(packet, 0) ||
           mdns_put_u16(packet, 0) ||
           mdns_put_u16(packet, 0);
}

static void mdns_finish_response(mdns_packet_t *packet, size_t count_pos,
                                 unsigned int answers)
{
    packet->bytes[count_pos] = (unsigned char) ((answers >> 8) & 0xff);
    packet->bytes[count_pos + 1] = (unsigned char) (answers & 0xff);
}

static int mdns_add_service_records(mdns_packet_t *packet,
                                    const mdnsd_service_t *service,
                                    const char *host_name, uint32_t ttl)
{
    if (!service->registered) {
        return 0;
    }

    return mdns_add_ptr(packet, "_services._dns-sd._udp.local", service->type, ttl) ||
           mdns_add_ptr(packet, service->type, service->name, ttl) ||
           mdns_add_srv(packet, service->name, service->port, host_name,
                        ttl ? MDNS_TTL_HOST : 0) ||
           mdns_add_txt(packet, service->name, &service->txt, ttl);
}

static int mdns_build_response(mdnsd_t *mdnsd, mdns_packet_t *packet,
                               const mdnsd_service_t *service,
                               int include_host, uint32_t ttl,
                               mdns_family_t family)
{
    size_t count_pos;
    unsigned int answers = 0;
    size_t before;

    if (mdns_begin_response(packet, &count_pos)) {
        return -1;
    }

    if (service && service->registered) {
        before = packet->length;
        if (mdns_add_service_records(packet, service, mdnsd->host_name, ttl)) {
            return -1;
        }
        if (packet->length != before) {
            answers += 4;
        }
    }

    if (include_host &&
        mdns_add_host_records(mdnsd, packet, ttl ? MDNS_TTL_HOST : 0,
                              &answers, family)) {
        return -1;
    }

    mdns_finish_response(packet, count_pos, answers);
    return answers ? 0 : -1;
}

static int mdns_build_combined_response(mdnsd_t *mdnsd, mdns_packet_t *packet,
                                        int include_airplay, int include_raop,
                                        int include_host, uint32_t ttl,
                                        mdns_family_t family)
{
    size_t count_pos;
    unsigned int answers = 0;
    size_t before;

    if (mdns_begin_response(packet, &count_pos)) {
        return -1;
    }

    if (include_airplay && mdnsd->airplay.registered) {
        before = packet->length;
        if (mdns_add_service_records(packet, &mdnsd->airplay, mdnsd->host_name,
                                     ttl)) {
            return -1;
        }
        if (packet->length != before) {
            answers += 4;
        }
    }

    if (include_raop && mdnsd->raop.registered) {
        before = packet->length;
        if (mdns_add_service_records(packet, &mdnsd->raop, mdnsd->host_name,
                                     ttl)) {
            return -1;
        }
        if (packet->length != before) {
            answers += 4;
        }
    }

    if (include_host &&
        mdns_add_host_records(mdnsd, packet, ttl ? MDNS_TTL_HOST : 0,
                              &answers, family)) {
        return -1;
    }

    if (!answers || packet->length > MDNS_COMBINED_PACKET_MAX) {
        return -1;
    }

    mdns_finish_response(packet, count_pos, answers);
    return 0;
}

static void mdns_send_packet4(mdnsd_t *mdnsd, const mdns_packet_t *packet,
                              const struct sockaddr_in *to)
{
    struct sockaddr_in addr;

    if (mdnsd->sock_fd4 == INVALID_SOCKET || !packet->length) {
        return;
    }

    if (to) {
        addr = *to;
    } else {
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(MDNS_PORT);
        inet_pton(AF_INET, MDNS_ADDR4, &addr.sin_addr);
    }

    if (!to && mdnsd->ipv4_addr) {
        struct in_addr iface;
        iface.s_addr = mdnsd->ipv4_addr;
        setsockopt(mdnsd->sock_fd4, IPPROTO_IP, IP_MULTICAST_IF, (const char *)&iface, sizeof(iface));
    }
    sendto(mdnsd->sock_fd4, (const char *) packet->bytes, (int) packet->length, 0,
           (struct sockaddr *) &addr, sizeof(addr));
}

static void mdns_send_packet6(mdnsd_t *mdnsd, const mdns_packet_t *packet,
                              const struct sockaddr_in6 *to)
{
    struct sockaddr_in6 addr;

    if (mdnsd->sock_fd6 == INVALID_SOCKET || !packet->length) {
        return;
    }

    if (to) {
        addr = *to;
    } else {
        memset(&addr, 0, sizeof(addr));
        addr.sin6_family = AF_INET6;
        addr.sin6_port = htons(MDNS_PORT);
        addr.sin6_scope_id = mdnsd->ipv6_scope_id;
        inet_pton(AF_INET6, MDNS_ADDR6, &addr.sin6_addr);
    }

    sendto(mdnsd->sock_fd6, (const char *) packet->bytes, (int) packet->length, 0,
           (struct sockaddr *) &addr, sizeof(addr));
}

static void mdns_send_service_locked(mdnsd_t *mdnsd, const mdnsd_service_t *service,
                                     int include_host, uint32_t ttl,
                                     mdns_family_t family, const void *to)
{
    mdns_packet_t packet;

    if (service->registered &&
        !mdns_build_response(mdnsd, &packet, service, include_host, ttl,
                             family)) {
        if (family == MDNS_FAMILY_IPV4) {
            mdns_send_packet4(mdnsd, &packet, (const struct sockaddr_in *) to);
        } else {
            mdns_send_packet6(mdnsd, &packet, (const struct sockaddr_in6 *) to);
        }
    }
}

static void mdns_send_response_locked(mdnsd_t *mdnsd, int include_airplay,
                                      int include_raop, int include_host,
                                      uint32_t ttl, mdns_family_t family,
                                      const void *to)
{
    mdns_packet_t packet;

    if (include_airplay && include_raop &&
        mdnsd->airplay.registered && mdnsd->raop.registered &&
        !mdns_build_combined_response(mdnsd, &packet, include_airplay,
                                      include_raop, include_host, ttl,
                                      family)) {
        if (family == MDNS_FAMILY_IPV4) {
            mdns_send_packet4(mdnsd, &packet, (const struct sockaddr_in *) to);
        } else {
            mdns_send_packet6(mdnsd, &packet, (const struct sockaddr_in6 *) to);
        }
        return;
    }

    if (include_airplay) {
        mdns_send_service_locked(mdnsd, &mdnsd->airplay, include_host, ttl,
                                 family, to);
    }
    if (include_raop) {
        mdns_send_service_locked(mdnsd, &mdnsd->raop, include_host, ttl,
                                 family, to);
    }
    if (include_host && !include_airplay && !include_raop &&
        !mdns_build_response(mdnsd, &packet, NULL, 1, ttl, family)) {
        if (family == MDNS_FAMILY_IPV4) {
            mdns_send_packet4(mdnsd, &packet, (const struct sockaddr_in *) to);
        } else {
            mdns_send_packet6(mdnsd, &packet, (const struct sockaddr_in6 *) to);
        }
    }
}

static void mdns_announce_locked(mdnsd_t *mdnsd, uint32_t ttl)
{
    for (int i = 0; i < mdnsd->interface_count; i++) {
        mdnsd->ipv4_addr = mdnsd->interfaces[i].addr;
        mdns_send_response_locked(mdnsd, 1, 1, 1, ttl, MDNS_FAMILY_IPV4, NULL);
    }
    mdns_send_response_locked(mdnsd, 1, 1, 1, ttl, MDNS_FAMILY_IPV6, NULL);
}

static int mdns_question_matches_service(const mdnsd_t *mdnsd, const char *name,
                                         uint16_t type, int *airplay, int *raop,
                                         int *host)
{
    if (mdns_name_equals(name, "_services._dns-sd._udp.local") &&
        mdns_query_type_matches(type, DNS_TYPE_PTR)) {
        if (mdnsd->airplay.registered) {
            *airplay = 1;
        }
        if (mdnsd->raop.registered) {
            *raop = 1;
        }
        return *airplay || *raop;
    }

    if (mdnsd->airplay.registered &&
        ((mdns_name_equals(name, mdnsd->airplay.type) &&
          mdns_query_type_matches(type, DNS_TYPE_PTR)) ||
         (mdns_name_equals(name, mdnsd->airplay.name) &&
          (mdns_query_type_matches(type, DNS_TYPE_TXT) ||
           mdns_query_type_matches(type, DNS_TYPE_SRV))))) {
        *airplay = 1;
        *host = 1;
        return 1;
    }

    if (mdnsd->raop.registered &&
        ((mdns_name_equals(name, mdnsd->raop.type) &&
          mdns_query_type_matches(type, DNS_TYPE_PTR)) ||
         (mdns_name_equals(name, mdnsd->raop.name) &&
          (mdns_query_type_matches(type, DNS_TYPE_TXT) ||
           mdns_query_type_matches(type, DNS_TYPE_SRV))))) {
        *raop = 1;
        *host = 1;
        return 1;
    }

    if (mdns_name_equals(name, mdnsd->host_name) &&
        (mdns_query_type_matches(type, DNS_TYPE_A) ||
         mdns_query_type_matches(type, DNS_TYPE_AAAA))) {
        *host = 1;
        return 1;
    }

    return 0;
}

static void mdns_handle_query(mdnsd_t *mdnsd, const unsigned char *bytes,
                              size_t length, mdns_family_t family,
                              const void *from, int from_port, unsigned int interface_index)
{
    uint16_t flags;
    uint16_t qdcount;
    size_t offset = 12;
    int include_airplay = 0;
    int include_raop = 0;
    int include_host = 0;
    int unicast_reply = 0;

    if (length < 12) {
        return;
    }

    flags = mdns_read_u16(bytes + 2);
    if (flags & 0x8000) {
        return;
    }

    qdcount = mdns_read_u16(bytes + 4);

    MUTEX_LOCK(mdnsd->mutex);
    if (family == MDNS_FAMILY_IPV4) {
        int found = 0;
        for (int i = 0; i < mdnsd->interface_count; i++) {
            if (mdnsd->interfaces[i].index == interface_index) {
                mdnsd->ipv4_addr = mdnsd->interfaces[i].addr;
                found = 1;
                break;
            }
        }
        if (!found) { MUTEX_UNLOCK(mdnsd->mutex); return; }
    }
    for (uint16_t i = 0; i < qdcount; i++) {
        char name[MDNSD_MAX_NAME];
        uint16_t type;
        uint16_t cls;

        if (mdns_read_name(bytes, length, &offset, name, sizeof(name)) ||
            offset + 4 > length) {
            break;
        }
        type = mdns_read_u16(bytes + offset);
        cls = mdns_read_u16(bytes + offset + 2);
        offset += 4;

        if (cls & DNS_UNICAST_RESPONSE) {
            unicast_reply = 1;
        }
        mdns_question_matches_service(mdnsd, name, type, &include_airplay,
                                      &include_raop, &include_host);
    }

    if (include_airplay || include_raop || include_host) {
        mdns_send_response_locked(mdnsd, include_airplay, include_raop,
                                  include_host, MDNSD_TTL_SERVICE, family,
                                  NULL);
        if (from && (unicast_reply || from_port != htons(MDNS_PORT))) {
            mdns_send_response_locked(mdnsd, include_airplay, include_raop,
                                      include_host, MDNSD_TTL_SERVICE, family,
                                      from);
        }
    }
    MUTEX_UNLOCK(mdnsd->mutex);
}

/* Windows calls this on one of its own threads when an IPv4 address is added,
 * removed or changed. The responder thread does the work. */
static VOID NETIOAPI_API_ mdns_address_changed(PVOID context, PMIB_UNICASTIPADDRESS_ROW row,
                                               MIB_NOTIFICATION_TYPE type)
{
    (void) row;
    (void) type;
    InterlockedExchange(&((mdnsd_t *) context)->change_pending, 1);
}

/* Follows the PC's networks while the receiver runs: Wi-Fi reconnecting, a new
 * DHCP address, a cable plugged in, or a network that was not up at launch.
 * `force` rejoins even when the list looks the same, because an adapter can
 * drop and return between two looks. */
static void mdns_refresh_interfaces(mdnsd_t *mdnsd, int force)
{
    mdns_interface_t fresh[MDNS_MAX_INTERFACES];
    int count = mdns_list_interfaces(fresh, MDNS_MAX_INTERFACES);

    if (count < 0) {
        return; /* The list could not be read; keep what works now. */
    }

    MUTEX_LOCK(mdnsd->mutex);
    if (mdnsd->running && mdnsd->sock_fd4 != INVALID_SOCKET &&
        (force || mdnsd->join_incomplete || count != mdnsd->seen_count ||
         memcmp(fresh, mdnsd->seen, (size_t) count * sizeof(*fresh)))) {
        mdns_join_interfaces_locked(mdnsd, mdnsd->sock_fd4, fresh, count);
        mdns_announce_locked(mdnsd, MDNSD_TTL_SERVICE);
    }
    MUTEX_UNLOCK(mdnsd->mutex);
}

static THREAD_RETVAL mdns_thread(void *arg)
{
    mdnsd_t *mdnsd = arg;
    ULONGLONG next_poll = GetTickCount64() + MDNS_INTERFACE_POLL_MS;
    ULONGLONG settle_at = 0;

    for (;;) {
        fd_set rfds;
        struct timeval tv;
        SOCKET fd4;
        SOCKET fd6;
        int running;
        int ret;
        ULONGLONG now;

        MUTEX_LOCK(mdnsd->mutex);
        fd4 = mdnsd->sock_fd4;
        fd6 = mdnsd->sock_fd6;
        running = mdnsd->running;
        MUTEX_UNLOCK(mdnsd->mutex);

        if (!running || (fd4 == INVALID_SOCKET && fd6 == INVALID_SOCKET)) {
            break;
        }

        now = GetTickCount64();
        if (InterlockedExchange(&mdnsd->change_pending, 0)) {
            settle_at = now + MDNS_CHANGE_SETTLE_MS;
        }
        if (settle_at && now >= settle_at) {
            settle_at = 0;
            next_poll = now + MDNS_INTERFACE_POLL_MS;
            mdns_refresh_interfaces(mdnsd, 1);
        } else if (now >= next_poll) {
            next_poll = now + MDNS_INTERFACE_POLL_MS;
            mdns_refresh_interfaces(mdnsd, 0);
        }

        FD_ZERO(&rfds);
        if (fd4 != INVALID_SOCKET) {
            FD_SET(fd4, &rfds);
        }
        if (fd6 != INVALID_SOCKET) {
            FD_SET(fd6, &rfds);
        }
        tv.tv_sec = 0;
        tv.tv_usec = 250000;

        /* On Winsock, nfds is ignored by select(); pass 0 so 64-bit SOCKET handles are never truncated. */
        ret = select(0, &rfds, NULL, NULL, &tv);
        if (ret == SOCKET_ERROR) {
            Sleep(250);
            continue;
        }
        if (ret > 0 && fd4 != INVALID_SOCKET && FD_ISSET(fd4, &rfds)) {
            unsigned char buffer[MDNS_MAX_PACKET];
            struct sockaddr_in from;
            char control[WSA_CMSG_SPACE(sizeof(IN_PKTINFO))];
            WSABUF data = { sizeof(buffer), (char *)buffer };
            WSAMSG msg;
            DWORD received = 0;
            unsigned int index = 0;
            memset(&msg, 0, sizeof(msg));
            msg.name = (struct sockaddr *)&from;
            msg.namelen = sizeof(from);
            msg.lpBuffers = &data;
            msg.dwBufferCount = 1;
            msg.Control.buf = control;
            msg.Control.len = sizeof(control);
            int rc = mdnsd->recvmsg_fn(fd4, &msg, &received, NULL, NULL);
            if (rc == 0) {
                for (WSACMSGHDR *c = WSA_CMSG_FIRSTHDR(&msg); c; c = WSA_CMSG_NXTHDR(&msg, c)) {
                    if (c->cmsg_level == IPPROTO_IP && c->cmsg_type == IP_PKTINFO) {
                        index = ((IN_PKTINFO *)WSA_CMSG_DATA(c))->ipi_ifindex;
                        break;
                    }
                }
            }
            if (rc == 0 && received > 0 && index) {
                mdns_handle_query(mdnsd, buffer, (size_t) received,
                                  MDNS_FAMILY_IPV4, &from, from.sin_port, index);
            }
        }
        if (ret > 0 && fd6 != INVALID_SOCKET && FD_ISSET(fd6, &rfds)) {
            unsigned char buffer[MDNS_MAX_PACKET];
            struct sockaddr_in6 from;
            socklen_t from_len = sizeof(from);
            int received = (int) recvfrom(fd6, (char *) buffer, sizeof(buffer), 0,
                                          (struct sockaddr *) &from, &from_len);
            if (received > 0) {
                mdns_handle_query(mdnsd, buffer, (size_t) received,
                                  MDNS_FAMILY_IPV6, &from, from.sin6_port, 0);
            }
        }
    }

    return NULL;
}

int mdnsd_txt_add(mdnsd_txt_t *txt, const char *key, const char *value)
{
    char item[256];
    int length = snprintf(item, sizeof(item), "%s=%s", key, value ? value : "");

    if (length < 0 || length > 255 ||
        txt->length + length + 1 > (int) sizeof(txt->bytes)) {
        return -1;
    }

    txt->bytes[txt->length++] = (unsigned char) length;
    memcpy(txt->bytes + txt->length, item, (size_t) length);
    txt->length += length;
    return 0;
}

mdnsd_t *mdnsd_init(const char *host_name)
{
    mdnsd_t *mdnsd = calloc(1, sizeof(*mdnsd));
    if (!mdnsd) {
        return NULL;
    }

    snprintf(mdnsd->host_name, sizeof(mdnsd->host_name), "%s",
             host_name && *host_name ? host_name : "UxPlay.local");
    mdnsd->sock_fd4 = INVALID_SOCKET;
    mdnsd->sock_fd6 = INVALID_SOCKET;
    MUTEX_CREATE(mdnsd->mutex);
    return mdnsd;
}

void mdnsd_destroy(mdnsd_t *mdnsd)
{
    if (!mdnsd) {
        return;
    }

    mdnsd_stop(mdnsd);
    MUTEX_DESTROY(mdnsd->mutex);
    free(mdnsd);
}

int mdnsd_start(mdnsd_t *mdnsd)
{
    if (!mdnsd) {
        return -1;
    }

    MUTEX_LOCK(mdnsd->mutex);
    if (mdnsd->running) {
        MUTEX_UNLOCK(mdnsd->mutex);
        return 0;
    }

    int error4 = 0;
    int error6 = 0;

    mdns_get_default_ipv6(mdnsd->ipv6_addr, &mdnsd->ipv6_scope_id);

    mdnsd->sock_fd4 = mdns_open_socket4(mdnsd, &error4);
    if (mdnsd->sock_fd4 != INVALID_SOCKET) {
        GUID guid = WSAID_WSARECVMSG;
        DWORD returned = 0;
        if (WSAIoctl(mdnsd->sock_fd4, SIO_GET_EXTENSION_FUNCTION_POINTER, &guid,
                     sizeof(guid), &mdnsd->recvmsg_fn, sizeof(mdnsd->recvmsg_fn),
                     &returned, NULL, NULL) != 0) {
            int err = SOCKET_GET_ERROR();
            error4 = err ? -err : -1;
            CLOSESOCKET(mdnsd->sock_fd4);
            mdnsd->sock_fd4 = INVALID_SOCKET;
        }
    }

    mdnsd->sock_fd6 = mdns_open_socket6(mdnsd->ipv6_scope_id, &error6);

    if (mdnsd->sock_fd4 == INVALID_SOCKET && mdnsd->sock_fd6 == INVALID_SOCKET) {
        MUTEX_UNLOCK(mdnsd->mutex);
        return error4 ? error4 : error6;
    }

    mdnsd->running = 1;
    THREAD_CREATE(mdnsd->thread, mdns_thread, mdnsd);
    if (!mdnsd->thread) {
        if (mdnsd->sock_fd4 != INVALID_SOCKET) {
            CLOSESOCKET(mdnsd->sock_fd4);
            mdnsd->sock_fd4 = INVALID_SOCKET;
        }
        if (mdnsd->sock_fd6 != INVALID_SOCKET) {
            CLOSESOCKET(mdnsd->sock_fd6);
            mdnsd->sock_fd6 = INVALID_SOCKET;
        }
        mdnsd->running = 0;
        MUTEX_UNLOCK(mdnsd->mutex);
        return -1;
    }

    /* Without the notification the periodic comparison still finds changes. */
    mdnsd->change_pending = 0;
    if (NotifyUnicastIpAddressChange(AF_INET, mdns_address_changed, mdnsd, FALSE,
                                     &mdnsd->change_handle) != NO_ERROR) {
        mdnsd->change_handle = NULL;
    }

    MUTEX_UNLOCK(mdnsd->mutex);
    return 0;
}

void mdnsd_stop(mdnsd_t *mdnsd)
{
    SOCKET fd4 = INVALID_SOCKET;
    SOCKET fd6 = INVALID_SOCKET;
    thread_handle_t thread = 0;
    HANDLE change_handle = NULL;

    if (!mdnsd) {
        return;
    }

    MUTEX_LOCK(mdnsd->mutex);
    if (mdnsd->running) {
        mdnsd->running = 0;
        fd4 = mdnsd->sock_fd4;
        fd6 = mdnsd->sock_fd6;
        thread = mdnsd->thread;
        change_handle = mdnsd->change_handle;
        mdnsd->sock_fd4 = INVALID_SOCKET;
        mdnsd->sock_fd6 = INVALID_SOCKET;
        mdnsd->thread = 0;
        mdnsd->change_handle = NULL;
    }
    MUTEX_UNLOCK(mdnsd->mutex);

    /* Returns once no callback is running, so none can touch freed memory.
       Called outside the mutex: the callback itself never takes it. */
    if (change_handle) {
        CancelMibChangeNotify2(change_handle);
    }

    /* Join first (select wakes within 250 ms) so the thread never holds a closed,
       possibly reused, socket handle. */
    if (thread) {
        THREAD_JOIN(thread);
    }
    if (fd4 != INVALID_SOCKET) {
        CLOSESOCKET(fd4);
    }
    if (fd6 != INVALID_SOCKET) {
        CLOSESOCKET(fd6);
    }
}

void mdnsd_set_services(mdnsd_t *mdnsd, const mdnsd_service_t *airplay,
                        const mdnsd_service_t *raop)
{
    if (!mdnsd) {
        return;
    }

    MUTEX_LOCK(mdnsd->mutex);
    if (airplay) {
        mdnsd->airplay = *airplay;
    } else {
        memset(&mdnsd->airplay, 0, sizeof(mdnsd->airplay));
    }
    if (raop) {
        mdnsd->raop = *raop;
    } else {
        memset(&mdnsd->raop, 0, sizeof(mdnsd->raop));
    }
    MUTEX_UNLOCK(mdnsd->mutex);
}

void mdnsd_announce(mdnsd_t *mdnsd, uint32_t ttl)
{
    if (!mdnsd) {
        return;
    }

    MUTEX_LOCK(mdnsd->mutex);
    mdns_announce_locked(mdnsd, ttl);
    MUTEX_UNLOCK(mdnsd->mutex);
}

void mdnsd_goodbye(mdnsd_t *mdnsd, const mdnsd_service_t *service)
{
    if (!mdnsd || !service) {
        return;
    }

    MUTEX_LOCK(mdnsd->mutex);
    for (int i = 0; i < mdnsd->interface_count; i++) {
        mdnsd->ipv4_addr = mdnsd->interfaces[i].addr;
        mdns_send_service_locked(mdnsd, service, 0, 0, MDNS_FAMILY_IPV4, NULL);
    }
    mdns_send_service_locked(mdnsd, service, 0, 0, MDNS_FAMILY_IPV6, NULL);
    MUTEX_UNLOCK(mdnsd->mutex);
}
