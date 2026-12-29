// No listener or advertisement. Exercise the first UDP receive with the same
// UxPlay clock state as a new receiver, even on SDKs without SIO_TIMESTAMPING.
#include <winsock2.h>
#include <ws2tcpip.h>
#include <cstdio>
#include <cstdlib>

#include "airplay_server.h"

typedef SSIZE_T ssize_t;
extern "C" {
#include "raop.h"
}

static void Require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "AirPlayTimingCheck failed: %s\n", what);
        std::exit(1);
    }
}

static void CheckReceive(logger_t* logger, int family) {
    const bool ipv6 = family == AF_INET6;
    const char* host = ipv6 ? "::1" : "127.0.0.1";
    raop_callbacks_t callbacks{};
    timing_protocol_t protocol = NTP;
    auto* ntp = raop_ntp_init(logger, &callbacks, host, ipv6 ? 16 : 4, 0, &protocol);
    Require(ntp != nullptr, "raop_ntp_init");

    const SOCKET sock = socket(family, SOCK_DGRAM, IPPROTO_UDP);
    Require(sock != INVALID_SOCKET, "socket");
    SOCKADDR_INET address{};
    address.si_family = static_cast<ADDRESS_FAMILY>(family);
    if (ipv6) {
        address.Ipv6.sin6_addr = in6addr_loopback;
    } else {
        address.Ipv4.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    }
    auto* endpoint = reinterpret_cast<sockaddr*>(&address);
    int length = ipv6 ? sizeof(address.Ipv6) : sizeof(address.Ipv4);
    Require(bind(sock, endpoint, length) == 0, "bind");
    Require(getsockname(sock, endpoint, &length) == 0, "getsockname");
    const DWORD timeout = 2000;
    Require(setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)) == 0,
            "receive timeout");

    auto* session = kernel_timestamp_session_create(ntp, static_cast<int>(sock));
    Require(session != nullptr, "timestamp session");
    // The fallback recvfrom path never divides, so check the divisor explicitly.
    LARGE_INTEGER frequency{};
    Require(QueryPerformanceFrequency(&frequency) && frequency.QuadPart > 0, "Windows performance counter");
    std::printf("AirPlay timing on %s: %s, session frequency %lld Hz, Windows %lld Hz\n", host,
                session->pWSARecvMsg_ptr ? "WSARecvMsg" : "recvfrom", session->qpc_frequency, frequency.QuadPart);
    Require(session->qpc_frequency == frequency.QuadPart, "uninitialized session frequency");

    // If Windows supplied no kernel timestamp, UxPlay switches to recvfrom
    // after the first datagram. The next packet must still get a clock time.
    for (char value : {'a', 'b'}) {
        Require(sendto(sock, &value, 1, 0, endpoint, length) == 1, "loopback send");
        char packet[128]{};
        uint64_t kernel = 0, clock = 0;
        const auto received = kernel_timestamp_session_recv(session, packet, sizeof(packet), nullptr, nullptr, &kernel, &clock);
        Require(received == 1 && packet[0] == value && clock > 0, "timestamped receive");
    }
    kernel_timestamp_session_destroy(session);  // closes sock
    raop_ntp_destroy(ntp);
}

int main() {
    WSADATA wsa{};
    Require(WSAStartup(MAKEWORD(2, 2), &wsa) == 0, "WSAStartup");
    AirPlayServer server;
    logger_t* logger = logger_init();
    Require(logger != nullptr, "logger_init");
    logger_set_callback(logger, [](void*, int, const char* msg) { std::fprintf(stderr, "%s\n", msg); }, nullptr);
    CheckReceive(logger, AF_INET);
    CheckReceive(logger, AF_INET6);
    logger_destroy(logger);
    WSACleanup();
    std::puts("AirPlayTimingCheck passed");
    return 0;
}
