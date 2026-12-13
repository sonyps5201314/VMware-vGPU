#pragma once
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

namespace jk {
class Descriptor {
    int handle = -1;

public:
    Descriptor() = default;
    explicit Descriptor(int fd) : handle(fd) {}
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    ~Descriptor() { reset(); }
    int fd() const { return handle; }
    int release() {
        const int value = handle;
        handle = -1;
        return value;
    }
    void reset(int value = -1) {
        if (handle >= 0)
            close(handle);
        handle = value;
    }
};

inline bool providerPath(uint64_t entry, sockaddr_un &address) {
    char directory[sizeof(address.sun_path)] = {};
    const auto len = confstr(_CS_DARWIN_USER_TEMP_DIR, directory, sizeof(directory));
    if (!entry || len <= 1 || len > sizeof(directory) || directory[len - 2] != '/')
        return false;
    directory[len - 2] = 0;
    struct stat info{};
    if (lstat(directory, &info) || !S_ISDIR(info.st_mode) || info.st_uid != geteuid() ||
        (info.st_mode & 0022))
        return false;
    address.sun_family = AF_UNIX;
    address.sun_len = sizeof(address);
    const int n = std::snprintf(address.sun_path, sizeof(address.sun_path),
                                "%s/jk-gpu-%llx.sock", directory, entry);
    return n > 0 && static_cast<size_t>(n) < sizeof(address.sun_path);
}

inline bool localChannel(int fd, int milliseconds) {
    uid_t uid;
    gid_t gid;
    int one = 1;
    timeval timeout{milliseconds / 1000, (milliseconds % 1000) * 1000};
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid() &&
           fcntl(fd, F_SETFD, FD_CLOEXEC) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0 &&
           setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0;
}

class ProviderLink {
    Descriptor connection;

public:
    bool supportsDraw(uint64_t entry) {
        const int fd = open(entry);
        uint8_t enabled = 0;
        return fd >= 0 && write(fd, "JKDRAW\n", 7) == 7 &&
               read(fd, &enabled, 1) == 1 && enabled == 1;
    }

    bool supportsWide(uint64_t entry) {
        const int fd = open(entry);
        uint8_t enabled = 0;
        return fd >= 0 && write(fd, "JKWIDE\n", 7) == 7 &&
               read(fd, &enabled, 1) == 1 && enabled == 2;
    }

    bool inspect(uint64_t entry, void *profile, size_t length, bool &pooled) {
        const int fd = open(entry);
        uint8_t mode = 0;
        if (fd < 0 || write(fd, "JKMODE\n", 7) != 7 || read(fd, &mode, 1) != 1 ||
            (mode != 1 && mode != 2))
            return false;
        pooled = mode == 2;
        return recv(fd, profile, length, MSG_WAITALL) == static_cast<ssize_t>(length);
    }

    int open(uint64_t entry) {
        sockaddr_un dest{};
        struct stat info{};
        if (!providerPath(entry, dest) || lstat(dest.sun_path, &info) || !S_ISSOCK(info.st_mode) ||
            info.st_uid != geteuid() || (info.st_mode & 0077))
            return -1;
        connection.reset(socket(AF_UNIX, SOCK_STREAM, 0));
        const int fd = connection.fd();
        if (fd < 0 || fcntl(fd, F_SETFL, O_NONBLOCK))
            return -1;
        if (connect(fd, reinterpret_cast<const sockaddr *>(&dest), sizeof(dest)) != 0) {
            if (errno != EINPROGRESS)
                return -1;
            pollfd item{fd, POLLOUT, 0};
            int error = 0;
            socklen_t n = sizeof(error);
            if (poll(&item, 1, 100) != 1 ||
                getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &n) != 0 || error != 0)
                return -1;
        }
        return !fcntl(fd, F_SETFL, 0) && localChannel(fd, 400) ? fd : -1;
    }
};
}
