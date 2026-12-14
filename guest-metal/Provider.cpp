#include "MetalNode.h"
#include "Catalog.h"
#include "Profile.hpp"
#include "ProviderLink.hpp"
#include "VMnet.hpp"
#include "Window.h"
#include "MappedWindow.h"
#include "Accelerator.h"
#include <IOKit/IOKitLib.h>
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <launch.h>
#include <os/log.h>
#include <pwd.h>
#include <string>
#include <vector>

namespace {
bool sendAll(int fd, const void *data, size_t length) {
    auto p = static_cast<const uint8_t *>(data);
    while (length) {
        ssize_t n = write(fd, p, length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        length -= n;
        p += n;
    }
    return true;
}

bool receive(int fd, void *data, size_t length) {
    auto p = static_cast<uint8_t *>(data);
    while (length) {
        ssize_t n = read(fd, p, length);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        length -= n;
        p += n;
    }
    return true;
}

uint64_t deviceID(io_service_t *retained = nullptr) {
    const auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_SERVICE));
    if (!service)
        return 0;
    io_iterator_t iter = IO_OBJECT_NULL;
    uint64_t entry = 0;
    unsigned count = 0;
    io_service_t selected = IO_OBJECT_NULL;
    if (IORegistryEntryGetChildIterator(service, kIOServicePlane, &iter) == KERN_SUCCESS) {
        while (auto child = IOIteratorNext(iter)) {
            if (IOObjectConformsTo(child, JK_METAL_SERVICE) && IOObjectConformsTo(child, "IOAccelerator")) {
                ++count;
                if (IORegistryEntryGetRegistryEntryID(child, &entry) != KERN_SUCCESS)
                    entry = 0;
                if (retained && count == 1 && IOObjectRetain(child) == KERN_SUCCESS)
                    selected = child;
            }
            IOObjectRelease(child);
        }
        IOObjectRelease(iter);
    }
    IOObjectRelease(service);
    if (selected) {
        if (count == 1 && entry)
            *retained = selected;
        else
            IOObjectRelease(selected);
    }
    return count == 1 ? entry : 0;
}

struct Listener {
    jk::Descriptor listener;
    sockaddr_un address{};
    struct stat identity{};
    bool bound = false;
    unsigned queries = 0;
    unsigned duringWork = 0;

    ~Listener() {
        stop();
    }

    void stop() {
        listener.reset();
        struct stat current{};
        if (bound && !lstat(address.sun_path, &current) && S_ISSOCK(current.st_mode) &&
            current.st_dev == identity.st_dev && current.st_ino == identity.st_ino)
            unlink(address.sun_path);
        bound = false;
    }

    bool start(uint64_t entry) {
        if (!jk::providerPath(entry, address))
            return false;
        listener.reset(socket(AF_UNIX, SOCK_STREAM, 0));
        const int fd = listener.fd();
        if (fd < 0 || bind(fd, reinterpret_cast<sockaddr *>(&address), sizeof(address)) ||
            lstat(address.sun_path, &identity) || !S_ISSOCK(identity.st_mode) ||
            identity.st_uid != geteuid() || (identity.st_mode & 0077))
            return false;
        bound = true;
        return listen(fd, 8) == 0;
    }

    // 设备枚举只读预取的能力页，不消费绘图会话，也不延长会话超时。
    int waitForWork(int host, int active, const jk::Profile &profile) {
        using namespace std::chrono;
        const auto deadline = steady_clock::now() + seconds(active < 0 ? 60 : 15);
        for (;;) {
            const auto left = duration_cast<milliseconds>(deadline - steady_clock::now()).count();
            if (left <= 0)
                return -1;
            pollfd events[] = {{listener.fd(), POLLIN, 0}, {host, POLLIN, 0}, {active, POLLIN, 0}};
            const int n = poll(events, 3, static_cast<int>(left));
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0 || events[1].revents)
                return -1;
            if (events[0].revents & POLLIN) {
                jk::Descriptor peer(accept(listener.fd(), nullptr, nullptr));
                char request[7];
                if (peer.fd() >= 0 && jk::localChannel(peer.fd(), 400) &&
                    receive(peer.fd(), request, sizeof(request))) {
                    const bool mode = !std::memcmp(request, "JKMODE\n", 7);
                    if (mode || !std::memcmp(request, "JKINFO\n", 7)) {
                        const uint8_t direct = 1;
                        if ((!mode || sendAll(peer.fd(), &direct, 1)) &&
                            sendAll(peer.fd(), &profile, sizeof(profile))) {
                            ++queries;
                            if (active >= 0)
                                ++duringWork;
                        }
                    } else if (active < 0 && !std::memcmp(request, "RGFX07\n", 7)) {
                        return peer.release();
                    }
                }
            } else if (events[0].revents) {
                return -1;
            }
            if (active >= 0 && events[2].revents)
                return events[2].revents & POLLIN ? active : -1;
        }
    }
};

struct Header {
    uint32_t op, length;
    bool allowed() const {
        switch (op) {
        case 1: return length == 24 || length == 56 || length == 104 || length == 512 || length == 7168;
        case 2: return length == 8;
        case 3: return length > 12 && length <= 65548;
        case 4: return length == 16;
        case 5: return length >= 112 && length <= 968 && !(length % 8);
        case 6: return length == 0;
        case 8: return length > 0 && length <= 65536;
        default: return false;
        }
    }
};
static_assert(sizeof(Header) == 8);

bool fixedReply(int host, void *out, size_t size) {
    uint32_t length = 0;
    return receive(host, &length, 4) && length == size && receive(host, out, size);
}

bool serve(int host, uint64_t entry, unsigned index) {
    constexpr char hello[] = "RGFX07\n";
    constexpr Header query{7, 0};
    jk::Profile profile{};
    uint8_t seed = 0;
    if (!sendAll(host, hello, 7) || !fixedReply(host, &seed, 1) || !seed ||
        !sendAll(host, &query, sizeof(query)) || !fixedReply(host, &profile, sizeof(profile)) ||
        !profile.valid())
        return false;
    Listener channel;
    if (deviceID() != entry || !channel.start(entry))
        return false;
    std::fprintf(stderr, "PROVIDER_READY index=%u entry=%llu seed=%u\n", index, entry, seed);
    std::fflush(stderr);
    jk::Descriptor app(channel.waitForWork(host, -1, profile));

    const int fd = app.fd();
    pid_t client = 0;
    socklen_t length = sizeof(client);
    if (fd < 0 || !jk::localChannel(fd, 15000) ||
        getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &client, &length) != 0 || client <= 0)
        return false;
    Header check{};
    if (!sendAll(fd, &seed, 1) || !receive(fd, &check, sizeof(check)) ||
        check.op != 7 || check.length || !sendAll(fd, &profile, sizeof(profile)))
        return false;
    std::fprintf(stderr, "PROVIDER_ACTIVE index=%u client=%d\n", index, client);
    std::fflush(stderr);
    uint64_t up = 7 + sizeof(query), down = 1 + sizeof(profile);
    std::vector<uint8_t> payload;
    for (unsigned step = 0; step < 8192; ++step) {
        Header next{};
        if (channel.waitForWork(host, fd, profile) != fd ||
            !receive(fd, &next, sizeof(next)) || !next.allowed())
            return false;
        payload.resize(sizeof(next) + next.length);
        std::memcpy(payload.data(), &next, sizeof(next));
        if (!receive(fd, payload.data() + sizeof(next), next.length) ||
            !sendAll(host, payload.data(), payload.size()))
            return false;
        up += payload.size();
        uint32_t n = 0;
        if (!receive(host, &n, 4) || !n || n > 8 * (65536 + 49))
            return false;
        payload.resize(n);
        if (!receive(host, payload.data(), n))
            return false;
        if (next.op == 6 && (n != 9 || std::memcmp(payload.data(), "RGFXPASS\n", 9)))
            return false;
        if (!sendAll(fd, payload.data(), n))
            return false;
        down += n;
        if (next.op == 6) {
            std::fprintf(stderr, "PROVIDER_DONE index=%u client=%d up=%llu down=%llu frames=%u queries=%u active_queries=%u\n",
                         index, client, up, down, step + 3, channel.queries, channel.duringWork);
            std::fflush(stderr);
            return true;
        }
    }
    return false;
}

#include "Multiplex.hpp"

// 第一次只读首块就关闭，第二次在同一槽位重新创建对象并读完短尾块。
bool drainProbe(uint64_t entry, bool abandon) {
    jk::ProviderLink link;
    uint8_t seed = 0, ack = 0;
    jk::Profile profile{};
    const Header info{7, 0}, create{1, sizeof(RgfxBufferOverHostMemory)}, readback{9, 16};
    const int fd = link.open(entry);
    if (fd < 0 || !link.ready(5000) || !sendAll(fd, "JKMUX1\n", 7) ||
        !receive(fd, &seed, 1) || !sendAll(fd, &info, sizeof(info)) ||
        !receive(fd, &profile, sizeof(profile)) || !profile.valid())
        return false;
    RgfxBufferOverHostMemory buffer{};
    buffer.header.type = RGFX_CMD_BUFFER_OVER_HOST_MEMORY;
    buffer.header.size = sizeof(buffer);
    buffer.obj_id = (uint64_t(2) << RGFX_CONTEXT_OBJ_ID_SHIFT) + 2;
    buffer.region_offset = RGFX_CONTEXT_ALLOCATIONS_OFFSET + JK_WINDOW_SIZE;
    buffer.length = abandon ? 8294400 : 2069760;
    const uint32_t range[] = {0, static_cast<uint32_t>(buffer.length)};
    if (!sendAll(fd, &create, sizeof(create)) || !sendAll(fd, &buffer, sizeof(buffer)) ||
        !receive(fd, &ack, 1) || ack != 1 || !sendAll(fd, &readback, sizeof(readback)) ||
        !sendAll(fd, &buffer.obj_id, 8) || !sendAll(fd, range, sizeof(range)))
        return false;
    std::vector<uint8_t> bytes(abandon ? 524288 : buffer.length);
    if (!receive(fd, bytes.data(), bytes.size()) ||
        std::any_of(bytes.begin(), bytes.end(), [](uint8_t b) { return b != 0; }))
        return false;
    if (!abandon) {
        const Header release{2, 8}, end{6, 0};
        char pass[9];
        if (!sendAll(fd, &release, sizeof(release)) || !sendAll(fd, &buffer.obj_id, 8) ||
            !receive(fd, &ack, 1) || ack != 2 || !sendAll(fd, &end, sizeof(end)) ||
            !receive(fd, pass, sizeof(pass)) || std::memcmp(pass, "RGFXPASS\n", sizeof(pass)))
            return false;
    }
    std::printf("DRAIN_PROBE client=%d seed=%u requested=%llu received=%zu\n",
                getpid(), seed, static_cast<unsigned long long>(buffer.length), bytes.size());
    return true;
}

bool activate(jk::Descriptor &listener, const char *name, const char *path) {
    int *fds = nullptr;
    size_t count = 0;
    const auto status = launch_activate_socket(name, &fds, &count);
    if (status) {
        os_log_error(OS_LOG_DEFAULT, "JKVgpu launchd socket %{public}s failed: %d", name, status);
        return false;
    }
    if (count == 1)
        listener.reset(fds[0]);
    else
        for (size_t i = 0; i < count; ++i)
            close(fds[i]);
    std::free(fds);
    struct sockaddr_un address{};
    socklen_t length = sizeof(address);
    int type = 0;
    socklen_t n = sizeof(type);
    const bool valid = listener.fd() >= 0 && !getsockname(listener.fd(), reinterpret_cast<sockaddr *>(&address), &length) &&
           address.sun_family == AF_UNIX && !std::strncmp(address.sun_path, path, sizeof(address.sun_path)) &&
           !getsockopt(listener.fd(), SOL_SOCKET, SO_TYPE, &type, &n) && type == SOCK_STREAM &&
           !fcntl(listener.fd(), F_SETFD, FD_CLOEXEC);
    if (!valid)
        os_log_error(OS_LOG_DEFAULT, "JKVgpu launchd socket %{public}s count=%zu family=%u path=%{public}s type=%d errno=%d",
                     name, count, address.sun_family, address.sun_path, type, errno);
    return valid;
}

bool systemChannels(uint64_t entry, jk::Descriptor &graphics) {
    sockaddr_un expected{};
    jk::Descriptor control;
    const auto path = std::string(jk::systemDirectory) + "/control.sock";
    if (!geteuid() || !jk::systemPath(entry, expected) ||
        !activate(graphics, "Graphics", expected.sun_path) ||
        !activate(control, "Control", path.c_str()))
        return false;
    pollfd event{control.fd(), POLLIN, 0};
    if (poll(&event, 1, 8000) != 1 || !(event.revents & POLLIN)) {
        os_log_error(OS_LOG_DEFAULT, "JKVgpu control unavailable: %d", event.revents);
        return false;
    }
    jk::Descriptor peer(accept(control.fd(), nullptr, nullptr));
    const int fd = peer.fd();
    if (fd < 0 || !jk::localChannel(fd, 5000) || fcntl(fd, F_SETFL, 0) ||
        dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0) {
        os_log_error(OS_LOG_DEFAULT, "JKVgpu control connection failed: %d", errno);
        return false;
    }
    return true;
}
}

int main(int argc, char **argv) {
    if (argc == 2 && (!std::strcmp(argv[1], "--drop-read") || !std::strcmp(argv[1], "--reuse-read")))
        return drainProbe(deviceID(), !std::strcmp(argv[1], "--drop-read")) ? 0 : 7;
    const bool output = (argc == 5 || argc == 6) && !std::strcmp(argv[4], "--display-launchd");
    const bool systemService = output || ((argc == 5 || argc == 6) && !std::strcmp(argv[4], "--launchd"));
    const bool live = systemService || (argc == 5 && !std::strcmp(argv[4], "--live"));
    const bool multiplex = argc == 5 && !std::strcmp(argv[4], "--mux");
    if (argc != 4 && !multiplex && !live)
        return 2;
    char *end = nullptr;
    const long sessions = std::strtol(argv[3], &end, 10);
    const auto entry = deviceID();
    if (*end || sessions < 1 || sessions > 16 || !entry)
        return 3;
    uint64_t bootEntry = 0;
    if (argc == 6) {
        errno = 0;
        bootEntry = std::strtoull(argv[5], &end, 10);
        if (errno || *end || !bootEntry || bootEntry == entry || argv[5][0] == '-')
            return 3;
    }
    if ((multiplex && (sessions < 2 || sessions > 4)) || (live && sessions > 4))
        return 3;
    umask(0077);
    jk::Descriptor graphics;
    if (systemService && !systemChannels(entry, graphics))
        return 8;
    jk::VMnet network;
    const int host = network.acceptHost(argv[1], argv[2]);
    if (host < 0)
        return 4;
    if (multiplex || live)
        return Multiplex().run(host, entry, static_cast<unsigned>(sessions), live, graphics, bootEntry, output) ? 0 : 6;
    std::fprintf(stderr, "PROVIDER_START pid=%d sessions=%ld entry=%llu\n", getpid(), sessions, entry);
    for (unsigned i = 1; i <= static_cast<unsigned>(sessions); ++i) {
        if (!serve(host, entry, i)) {
            std::fprintf(stderr, "PROVIDER_STOP index=%u errno=%d\n", i, errno);
            return 5;
        }
    }
    return 0;
}
