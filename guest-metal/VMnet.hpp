#pragma once
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace jk {
class VMnet {
    int fd = -1;

    static bool privateIP(const in_addr &addr) {
        const auto ip = ntohl(addr.s_addr);
        return (ip >> 24) == 10 || (ip >> 20) == 0xac1 || (ip >> 16) == 0xc0a8;
    }

    bool configure() {
        int one = 1;
        const timeval delay{15, 0};
        return setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) == 0 &&
               setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0 &&
               setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &delay, sizeof(delay)) == 0 &&
               setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &delay, sizeof(delay)) == 0;
    }

public:
    VMnet() = default;
    VMnet(const VMnet &) = delete;
    VMnet &operator=(const VMnet &) = delete;
    ~VMnet() {
        if (fd >= 0)
            close(fd);
    }

    int acceptHost(const char *address, const char *host) {
        sockaddr_in local{};
        local.sin_len = sizeof(local);
        local.sin_family = AF_INET;
        in_addr expected{};
        if (fd >= 0 || !address || !host || inet_pton(AF_INET, address, &local.sin_addr) != 1 ||
            inet_pton(AF_INET, host, &expected) != 1 || !privateIP(local.sin_addr) ||
            !privateIP(expected) || local.sin_addr.s_addr == expected.s_addr)
            return -1;
        int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listener < 0)
            return -1;
        socklen_t size = sizeof(local);
        if (bind(listener, reinterpret_cast<sockaddr *>(&local), size) != 0 || listen(listener, 1) != 0 ||
            getsockname(listener, reinterpret_cast<sockaddr *>(&local), &size) != 0) {
            close(listener);
            return -1;
        }
        std::fprintf(stderr, "VMNET_READY address=%s port=%u host=%s\n", address, ntohs(local.sin_port), host);
        std::fflush(stderr);
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + seconds(30);
        for (;;) {
            const auto remaining = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (remaining <= 0)
                break;
            pollfd event{listener, POLLIN, 0};
            const int ready = poll(&event, 1, static_cast<int>(remaining));
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0 || !(event.revents & POLLIN))
                break;
            sockaddr_in peer{};
            size = sizeof(peer);
            int candidate = accept(listener, reinterpret_cast<sockaddr *>(&peer), &size);
            if (candidate < 0)
                continue;
            if (peer.sin_family == AF_INET && peer.sin_addr.s_addr == expected.s_addr) {
                fd = candidate;
                break;
            }
            close(candidate);
        }
        close(listener);
        return fd >= 0 && configure() ? fd : -1;
    }
};
}
