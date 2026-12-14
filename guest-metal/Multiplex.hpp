#pragma once
#include <chrono>

// 驱动映射只交给图形服务。各进程的队列和对象表保持私有，窗口按编号分段收发。
class Multiplex {
    static constexpr unsigned limit = 4;
    static constexpr uint32_t cancelOp = UINT32_MAX;
    static constexpr uint32_t chunk = 512 * 1024;
    static constexpr unsigned stride = JK_WINDOW_SIZE / limit;
    static constexpr unsigned usable = stride - 16;
    static_assert(usable >= 65548 + 8 + 12);
    struct Frame {
        uint32_t slot, seq, length;
    };
    static_assert(sizeof(Frame) == 12);
    struct Lane {
        jk::Descriptor peer;
        uint32_t token = 0;
        pid_t client = 0;
        uint8_t seed = 0;
        uint32_t next = 0;
        uint32_t pending = 0;
        uint32_t remaining = 0;
        uint32_t lastOp = 0;
        uint32_t lastSize = 0;
        uint32_t submits = 0;
        bool retiring = false;
        uint32_t overlapping = 0;
        uint32_t afterCancel = 0;
        uint64_t up = 15, down = 1 + sizeof(jk::Profile);
        uint64_t staged = 0;
    };
    std::array<Lane, limit> lanes;
    jk::WindowMapping mapping;
    jk::Profile profile{};
    Listener channel;
    int host = -1;
    unsigned count = 0, started = 0, finished = 0;
    unsigned inFlight = 0, peakFlight = 0, peakActive = 0;
    unsigned cancellations = 0;
    bool live = false, draining = false, ping = false;
    uid_t displayUser = 0;
    uint64_t outputEntry = 0;
    bool sharedOutput = false, outputPending = false;
    uint32_t pings = 0;
    JKOutputHeader submitted{}, acknowledged{};
    std::array<uint8_t, sizeof(JKOutputHeader) + JK_OUTPUT_LIMIT * 16> state{};
    uint32_t control = 2;
    uint8_t first = 0;

    static uint8_t seedFor(uint8_t first, unsigned token) {
        const unsigned id = token - 1;
        return first + 17 * ((id % limit + id / limit) % limit);
    }

    uint8_t *base(unsigned i) { return mapping.data() + i * stride; }

    bool guarded() {
        for (unsigned i = 0; i < limit; ++i) {
            for (unsigned j = usable; j < stride; ++j)
                if (base(i)[j] != static_cast<uint8_t>(0xA0 + i))
                    return false;
        }
        return true;
    }

    bool connectBackend() {
        uint8_t request[11];
        std::memcpy(request, sharedOutput ? "RGFXM9\n" : live ? "RGFXM8\n" : "RGFXM1\n", 7);
        std::memcpy(request + 7, &count, 4);
        if (!sendAll(host, request, sizeof(request)))
            return false;
        for (unsigned i = 0; i < count; ++i)
            lanes[i].token = i + 1;
        if (live) {
            Frame f{};
            if (!receive(host, &f, sizeof(f)) || f.slot || f.seq || f.length != 1 ||
                !receive(host, &first, 1) || !first || first > 76 ||
                !receive(host, &f, sizeof(f)) || f.slot || f.seq != 1 || f.length != sizeof(profile) ||
                !receive(host, &profile, sizeof(profile)) || !profile.valid())
                return false;
            for (unsigned i = 0; i < count; ++i) {
                lanes[i].next = 2;
                lanes[i].seed = seedFor(first, i + 1);
            }
            return true;
        }
        bool loaded = false;
        for (unsigned n = 0; n < count * 2; ++n) {
            Frame f{};
            if (!receive(host, &f, sizeof(f)) || !f.slot || f.slot > count)
                return false;
            auto &lane = lanes[f.slot - 1];
            if (f.seq != lane.next || f.seq > 1)
                return false;
            if (!f.seq) {
                if (f.length != 1 || !receive(host, &lane.seed, 1) || !lane.seed)
                    return false;
            } else {
                jk::Profile caps{};
                if (f.length != sizeof(caps) || !receive(host, &caps, sizeof(caps)) || !caps.valid() ||
                    (loaded && std::memcmp(&profile, &caps, sizeof(caps))))
                    return false;
                profile = caps;
                loaded = true;
            }
            ++lane.next;
        }
        return loaded;
    }

    // 颜色状态只从本次发布的驱动读取，不接受应用随图像传入的管线状态。
    uint32_t outputState(uint8_t *dst) {
        if (!sharedOutput || !live || !displayUser)
            return 0;
        auto service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_PUBLISHED));
        if (!service)
            return 0;
        uint64_t entry = 0;
        const bool valid = IORegistryEntryGetRegistryEntryID(service, &entry) == KERN_SUCCESS &&
                           entry && (!outputEntry || outputEntry == entry);
        auto value = valid ? IORegistryEntryCreateCFProperty(service,CFSTR(JK_OUTPUT_KEY),kCFAllocatorDefault,0)
                           : nullptr;
        IOObjectRelease(service);
        if (!value)
            return 0;
        auto data = static_cast<CFDataRef>(value);
        const auto n = CFGetTypeID(value) == CFDataGetTypeID() ? CFDataGetLength(data) : 0;
        JKOutputHeader info{};
        if (n >= static_cast<CFIndex>(sizeof(info)))
            std::memcpy(&info,CFDataGetBytePtr(data),sizeof(info));
        const bool ready = info.version == JK_OUTPUT_VERSION && info.entry == entry &&
            info.entries >= 2 && info.entries <= JK_OUTPUT_LIMIT && info.owner && info.flushes &&
            info.width && info.height && info.width <= 4096 && info.height <= 4096 &&
            ((info.width + 63u) & ~63u) * ((info.height + 1u) & ~1u) <= 4194304u &&
            n == static_cast<CFIndex>(sizeof(info) + info.entries * 16);
        if (ready) {
            outputEntry = entry;
            if (dst)
                std::memcpy(dst,CFDataGetBytePtr(data),static_cast<size_t>(n));
        }
        CFRelease(value);
        return ready ? static_cast<uint32_t>(n) : 0;
    }

    static bool sameOutput(const JKOutputHeader &a, const JKOutputHeader &b) {
        return a.entry == b.entry && a.owner == b.owner && a.generation == b.generation &&
               a.transaction == b.transaction && a.checksum == b.checksum && a.entries == b.entries &&
               a.width == b.width && a.height == b.height && a.stride == b.stride;
    }

    bool programOutput() {
        if (ping || outputPending)
            return true;
        const auto n = outputState(state.data());
        if (!n) {
            acknowledged = {};
            return true;
        }
        std::memcpy(&submitted, state.data(), sizeof(submitted));
        if (sameOutput(submitted, acknowledged))
            return true;
        const Frame controlFrame{0, 2, n};
        if (!sendAll(host, &controlFrame, sizeof(controlFrame)) || !sendAll(host, state.data(), n))
            return false;
        outputPending = true;
        return true;
    }

    bool acceptOne() {
        jk::Descriptor client(accept(channel.listener.fd(), nullptr, nullptr));
        char request[7];
        const int fd = client.fd();
        uid_t uid;
        gid_t gid;
        if (fd < 0 || getpeereid(fd, &uid, &gid) ||
            (uid != geteuid() && (!displayUser || uid != displayUser)) ||
            !jk::localChannel(fd, 400, uid) || !receive(fd, request, sizeof(request)))
            return true;
        if (!std::memcmp(request, "JKMODE\n", 7)) {
            const uint8_t pooled = 2;
            if (sendAll(fd, &pooled, 1) && sendAll(fd, &profile, sizeof(profile)))
                ++channel.queries;
            return true;
        }
        if (!std::memcmp(request, "JKWIDE\n", 7)) {
            const uint8_t enabled = live ? 2 : 0;
            sendAll(fd, &enabled, 1);
            return true;
        }
        if (!std::memcmp(request, "JKOUT2\n", 7)) {
            const uint32_t dimensions[] = {acknowledged.width, acknowledged.height};
            sendAll(fd, dimensions, sizeof(dimensions));
            return true;
        }
        if (!std::memcmp(request, "JKDRAW\n", 7) || !std::memcmp(request, "JKDUAL\n", 7) ||
            !std::memcmp(request, "JKARGS\n", 7) || !std::memcmp(request, "JKDEP1\n", 7) ||
            !std::memcmp(request, "JKLIB1\n", 7) || !std::memcmp(request, "JKBUF1\n", 7)) {
            const uint8_t enabled = live ? 1 : 0;
            sendAll(fd, &enabled, 1);
            return true;
        }
        if (!std::memcmp(request, "JKIOS1\n", 7) || !std::memcmp(request, "JKIOS2\n", 7)) {
            const uint8_t enabled = live ? 1 : 0;
            sendAll(fd, &enabled, 1);
            return true;
        }
        if (std::memcmp(request, "JKMUX1\n", 7))
            return true;
        unsigned i = live ? 0 : started;
        while (i < count && (lanes[i].peer.fd() >= 0 || lanes[i].pending))
            ++i;
        if (i == count) {
            if (live)
                std::fprintf(stderr, "LIVE_BUSY active=%u\n", started - finished);
            return true;
        }
        auto &lane = lanes[i];
        pid_t pid = 0;
        socklen_t length = sizeof(pid);
        Header query{};
        if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &length) || pid <= 0 ||
            !sendAll(fd, &lane.seed, 1) || !receive(fd, &query, sizeof(query)) ||
            query.op != 7 || query.length || !sendAll(fd, &profile, sizeof(profile)) ||
            !jk::localChannel(fd, 15000, uid))
            return live;
        lane.client = pid;
        lane.peer.reset(client.release());
        if (displayUser)
            std::fprintf(stderr, "SYSTEM_QUEUE client=%d uid=%u slot=%u\n", pid, uid, lane.token);
        ++started;
        peakActive = std::max(peakActive, started - finished);
        std::fprintf(stderr, "MUX_ACTIVE slot=%u client=%d seed=%u live=%u offset=%u\n",
                     lane.token, lane.client, lane.seed, started - finished, i * stride);
        std::fflush(stderr);
        return true;
    }

    bool cancel(unsigned i, bool retiring = false) {
        auto &lane = lanes[i];
        if (lane.pending)
            return false;
        lane.retiring = retiring;
        if (retiring)
            std::fprintf(stderr, "MUX_RETIRE slot=%u client=%d submits=%u pending=%u\n",
                         lane.token, lane.client, lane.submits, lane.pending);
        else if (live && displayUser)
            std::fprintf(stderr, "MUX_DISCONNECT slot=%u client=%d op=%u bytes=%u submits=%u\n",
                         lane.token, lane.client, lane.lastOp, lane.lastSize, lane.submits);
        lane.peer.reset();
        const Frame stop{lane.token, lane.next, 0};
        if (!sendAll(host, &stop, sizeof(stop)))
            return false;
        lane.pending = cancelOp;
        peakFlight = std::max(peakFlight, ++inFlight);
        return true;
    }

    bool request(unsigned i) {
        auto &lane = lanes[i];
        Header h{};
        auto *buffer = base(i);
        if (lane.pending || lane.next >= (live ? UINT32_MAX : 8193u))
            return false;
        if (!receive(lane.peer.fd(), &h, sizeof(h)) || h.length > usable - sizeof(Frame) - sizeof(h))
            return cancel(i);
        const bool output = sharedOutput && h.op == 12 && h.length == 32 && outputEntry;
        const bool stream = output || (live && h.op == 9 && h.length == 16);
        const bool surface = h.length == sizeof(RgfxTextureFromIOSurface) + sizeof(RgfxSurfaceFacts);
        const bool shader = h.length >= sizeof(RgfxLibraryCreate) + 88 && h.length <= 16384 && !(h.length % 8);
        const bool sync = live && h.op == 5 && (h.length == sizeof(RgfxCommandBuffer) ||
                        h.length == 72 || h.length == 88 ||
                        (h.length > 968 && h.length <= 16384 && !(h.length % 8)));
        const bool layout = live && h.op == 10 && h.length >= sizeof(RgfxArgumentLayoutQuery) &&
                            h.length <= 4096 && !(h.length % 8);
        const bool depth = h.length == sizeof(RgfxDepthStencilCreate);
        const bool library = live && h.op == 11 && h.length >= 16 && h.length <= 65544 && !(h.length % 8);
        if (!h.allowed() && !stream && !sync && !layout && !library && !(live && h.op == 1 && (surface || shader || depth)))
            return cancel(i);
        auto *payload = buffer + sizeof(Frame) + sizeof(h);
        if (!receive(lane.peer.fd(), payload, h.length))
            return cancel(i);
        if (output) {
            JKOutputHeader current{};
            if (outputState(state.data()))
                std::memcpy(&current, state.data(), sizeof(current));
            if (current.entry && !outputPending && sameOutput(current, acknowledged)) {
                std::memcpy(payload + h.length, &current, sizeof(current));
                h.length += sizeof(current);
            } else {
                std::fprintf(stderr,"OUTPUT_WITHDRAWN slot=%u client=%d\n",lane.token,lane.client);
                h = {9,16};
            }
        }
        const Frame f{lane.token, lane.next, static_cast<uint32_t>(sizeof(h) + h.length)};
        std::memcpy(buffer, &f, sizeof(f));
        std::memcpy(buffer + sizeof(f), &h, sizeof(h));
        if (stream) {
            const auto *data = buffer + sizeof(f) + sizeof(h);
            uint32_t offset = 0, bytes = 0;
            std::memcpy(&offset, data + 8, 4);
            std::memcpy(&bytes, data + 12, 4);
            if (offset || bytes <= 65536 || bytes > 16 * 1024 * 1024 ||
                UINT32_MAX - lane.next <= (bytes + chunk - 1) / chunk)
                return cancel(i);
            lane.remaining = bytes;
        }
        if (!sendAll(host, buffer, sizeof(f) + f.length))
            return false;
        lane.up += f.length;
        lane.staged += sizeof(f) + f.length;
        lane.pending = h.op;
        lane.lastOp = h.op;
        lane.lastSize = h.length;
        if (h.op == 5 || h.op == 8) {
            ++lane.submits;
            if (started - finished >= 2)
                ++lane.overlapping;
            if (cancellations)
                ++lane.afterCancel;
        }
        peakFlight = std::max(peakFlight, ++inFlight);
        return true;
    }

    bool answer() {
        Frame f{};
        if (!receive(host, &f, sizeof(f)) ||
            f.length > 8 * (65536 + 49))
            return false;
        if (!f.slot) {
            if (!live || f.seq != control || (!ping && !outputPending))
                return false;
            if (outputPending) {
                struct { uint64_t entry; uint32_t generation, checksum; uint64_t seq; } ack{};
                if (f.length != sizeof(ack) || !receive(host, &ack, sizeof(ack)) ||
                    ack.entry != submitted.entry || ack.generation != submitted.generation ||
                    ack.checksum != submitted.checksum || !ack.seq)
                    return false;
                acknowledged = submitted;
                outputPending = false;
                std::fprintf(stderr,"OUTPUT_READY entry=%llu owner=%u generation=%u transaction=%u hash=%u flushes=%u ack=%llu\n",
                             ack.entry,submitted.owner,ack.generation,submitted.transaction,ack.checksum,submitted.flushes,ack.seq);
            } else if (f.length) {
                return false;
            } else {
                ++pings;
            }
            ++control;
            ping = false;
            return true;
        }
        const unsigned i = (f.slot - 1) % limit;
        if (i >= count)
            return false;
        auto &lane = lanes[i];
        const bool rejected = live && !f.length && lane.pending != cancelOp;
        if (lane.token != f.slot || !lane.pending || f.seq != lane.next ||
            !inFlight || (!rejected && (f.length == 0) != (lane.pending == cancelOp)))
            return false;
        auto *buffer = base(i);
        const bool stream = lane.pending == 9 || lane.pending == 12;
        if (!rejected && stream && f.length != std::min(chunk, lane.remaining))
            return false;
        bool writable = lane.peer.fd() >= 0;
        for (uint32_t left = f.length; left;) {
            const auto n = std::min(usable, left);
            if (!receive(host, buffer, n) ||
                (lane.pending == 6 && (f.length != 9 || std::memcmp(buffer, "RGFXPASS\n", 9))))
                return false;
            if (writable)
                writable = sendAll(lane.peer.fd(), buffer, n);
            left -= n;
        }
        lane.down += f.length;
        lane.staged += f.length;
        ++lane.next;
        // 一次图层请求可以连续返回多帧。每帧后回到 poll，让其他队列也能推进。
        if (!rejected && stream) {
            lane.remaining -= f.length;
            if (!writable)
                lane.peer.reset();
            if (lane.remaining)
                return true;
        }
        --inFlight;
        if (rejected || lane.pending == 6 || lane.pending == cancelOp) {
            lane.peer.reset();
            ++finished;
            cancellations += rejected || lane.pending == cancelOp;
            std::fprintf(stderr, "%s slot=%u client=%d frames=%u up=%llu down=%llu staged=%llu overlapping=%u after_cancel=%u\n",
                         rejected ? "MUX_REJECT" : lane.pending == 6 ? "MUX_DONE" :
                         lane.retiring ? "MUX_RETIRED" : "MUX_CANCEL",
                         f.slot, lane.client, lane.next, lane.up, lane.down, lane.staged, lane.overlapping, lane.afterCancel);
            std::memset(buffer, 0, usable);
            if (live) {
                if (lane.token > UINT32_MAX - limit)
                    return false;
                lane.token += limit;
                lane.seed = seedFor(first, lane.token);
                lane.client = 0;
                lane.retiring = false;
                lane.next = 2;
                lane.remaining = 0;
                lane.lastOp = lane.lastSize = lane.submits = 0;
                lane.overlapping = lane.afterCancel = 0;
                lane.up = 15;
                lane.down = 1 + sizeof(jk::Profile);
                lane.staged = 0;
            }
        } else if (!writable) {
            // 应用在 GPU 回读期间退出，先读完整条应答再取消本队列。
            lane.pending = 0;
            return cancel(i);
        }
        lane.pending = 0;
        return true;
    }

public:
    bool run(int connection, uint64_t entry, unsigned sessions, bool continuous, jk::Descriptor &graphics,
             uint64_t bootEntry, bool output) {
        live = continuous;
        sharedOutput = output;
        count = sessions;
        host = connection;
        if (!connectBackend())
            return false;
        io_service_t port = IO_OBJECT_NULL;
        uint64_t id = 0;
        unsigned type = JK_ACCEL_CONNECTION;
        if (bootEntry) {
            if (graphics.fd() < 0 || !live)
                return false;
            port = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(bootEntry));
            uint64_t actual = 0;
            if (port && IOObjectConformsTo(port, JK_PUBLISHED) &&
                IORegistryEntryGetRegistryEntryID(port, &actual) == KERN_SUCCESS && actual == bootEntry &&
                jk::property(port, CFSTR("JKPublicationMode"), JK_CONTROL_METAL)) {
                auto value = IORegistryEntryCreateCFProperty(port, CFSTR(JK_METAL_BACKEND), kCFAllocatorDefault, 0);
                if (value && CFGetTypeID(value) == CFNumberGetTypeID())
                    CFNumberGetValue(static_cast<CFNumberRef>(value), kCFNumberSInt64Type, &id);
                if (value)
                    CFRelease(value);
            }
            type = JK_BOOT_WINDOW;
        } else {
            id = deviceID(&port);
        }
        const bool opened = port && id == entry && mapping.open(port, type);
        if (port)
            IOObjectRelease(port);
        if (!opened)
            return false;
        for (unsigned i = 0; i < JK_WINDOW_SIZE; ++i)
            if (mapping.data()[i])
                return false;
        for (unsigned i = 0; i < limit; ++i)
            std::memset(base(i) + usable, 0xA0 + i, stride - usable);
        if (graphics.fd() >= 0) {
            const auto *account = getpwnam("_windowserver");
            if (!live || !account || !account->pw_uid || account->pw_uid == geteuid())
                return false;
            displayUser = account->pw_uid;
            channel.listener.reset(graphics.release());
        } else if (!channel.start(entry)) {
            return false;
        }
        std::fprintf(stderr, "MUX_READY pid=%d entry=%llu type=%u abi=%u bytes=%u stride=%u slots=%u\n",
                     getpid(), entry, type, JK_ABI, JK_WINDOW_SIZE, stride, count);
        if (displayUser)
            std::fprintf(stderr, "SYSTEM_READY pid=%d owner=%u display=%u\n", getpid(), geteuid(), displayUser);
        std::fflush(stderr);
        using Clock = std::chrono::steady_clock;
        auto until = Clock::time_point::max();
        auto nextDisplay = Clock::now();
        auto lastActivity = Clock::now();
        while (live ? (!draining || finished != started || ping || outputPending) : finished < count) {
            if (sharedOutput && !draining && Clock::now() >= nextDisplay) {
                if (!programOutput())
                    return false;
                nextDisplay = Clock::now() + std::chrono::milliseconds(200);
            }
            // 登录项可以始终持有设备。仅在启动服务明确停服后，先收完在途应答，再回收空闲连接。
            const bool retiring = draining && bootEntry;
            if (retiring && Clock::now() >= until) {
                for (unsigned i = 0; i < count; ++i)
                    if (lanes[i].peer.fd() >= 0 && !lanes[i].pending && !cancel(i, true))
                        return false;
            }
            pollfd events[limit + 3] = {{host, POLLIN, 0}, {channel.listener.fd(), POLLIN, 0},
                                        {live && !draining ? STDIN_FILENO : -1, POLLIN, 0}};
            for (unsigned i = 0; i < count; ++i)
                events[i + 3] = {lanes[i].pending ? -1 : lanes[i].peer.fd(), POLLIN, 0};
            const bool grace = retiring && Clock::now() < until;
            const bool watch = sharedOutput && !draining;
            const int ready = poll(events, count + 3, watch ? 200 : grace ? 250 : live ? 10000 : 60000);
            if (ready < 0 && errno == EINTR)
                continue;
            if (!ready && grace)
                continue;
            if (watch && !ready && Clock::now() - lastActivity < std::chrono::seconds(10))
                continue;
            lastActivity = Clock::now();
            if (live && !ready && !ping && !outputPending) {
                const Frame heartbeat{0, 1, 0};
                if (!sendAll(host, &heartbeat, sizeof(heartbeat)))
                    return false;
                ping = true;
                continue;
            }
            if (ready <= 0 || (events[0].revents && (!(events[0].revents & POLLIN) || !answer())))
                return false;
            if (events[2].revents) {
                char action = 0;
                const auto n = read(STDIN_FILENO, &action, 1);
                if (n < 0 || (n && action != 'Q'))
                    return false;
                draining = true;
                until = Clock::now() + std::chrono::seconds(2);
                channel.stop();
                std::fprintf(stderr, "LIVE_DRAIN active=%u\n", started - finished);
            }
            if (!draining && events[1].revents && (!(events[1].revents & POLLIN) || !acceptOne()))
                return false;
            for (unsigned i = 0; i < count; ++i)
                if (events[i + 3].revents &&
                    !(events[i + 3].revents & POLLIN ? request(i) : cancel(i)))
                    return false;
            if (!guarded())
                return false;
        }
        if (inFlight)
            return false;
        if (live) {
            const Frame stop{};
            Frame ack{};
            char end[9];
            if (!sendAll(host, &stop, sizeof(stop)) || !receive(host, &ack, sizeof(ack)) ||
                ack.slot || ack.seq != control || ack.length != sizeof(end) ||
                !receive(host, end, sizeof(end)) || std::memcmp(end, "RGFXSTOP\n", 9))
                return false;
            std::fprintf(stderr, "LIVE_STOP sessions=%u pings=%u\n", finished, pings);
        }
        std::memset(mapping.data(), 0, JK_WINDOW_SIZE);
        if (!mapping.close()) {
            std::fprintf(stderr, "MUX_WINDOW_CLOSE_FAILED type=%u\n", type);
            return false;
        }
        std::fprintf(stderr, "MUX_CLOSED active=%u inflight=%u queries=%u guards=1 released=1\n",
                     peakActive, peakFlight, channel.queries);
        return true;
    }
};
