#pragma once

// 驱动映射只交给图形服务。各进程的队列和对象表保持私有，窗口按编号分段收发。
class Multiplex {
    static constexpr unsigned limit = 4;
    static constexpr uint32_t cancelOp = UINT32_MAX;
    static constexpr unsigned stride = JK_WINDOW_SIZE / limit;
    static constexpr unsigned usable = stride - 16;
    static_assert(usable >= 65548 + 8 + 12);
    struct Frame {
        uint32_t slot, seq, length;
    };
    static_assert(sizeof(Frame) == 12);
    struct Lane {
        jk::Descriptor peer;
        pid_t client = 0;
        uint8_t seed = 0;
        uint32_t next = 0;
        uint32_t pending = 0;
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
        std::memcpy(request, "RGFXM1\n", 7);
        std::memcpy(request + 7, &count, 4);
        if (!sendAll(host, request, sizeof(request)))
            return false;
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

    bool acceptOne() {
        jk::Descriptor client(accept(channel.listener.fd(), nullptr, nullptr));
        char request[7];
        const int fd = client.fd();
        if (fd < 0 || !jk::localChannel(fd, 400) || !receive(fd, request, sizeof(request)))
            return true;
        if (!std::memcmp(request, "JKMODE\n", 7)) {
            const uint8_t pooled = 2;
            if (sendAll(fd, &pooled, 1) && sendAll(fd, &profile, sizeof(profile)))
                ++channel.queries;
            return true;
        }
        if (std::memcmp(request, "JKMUX1\n", 7) || started == count)
            return true;
        auto &lane = lanes[started];
        socklen_t length = sizeof(lane.client);
        Header query{};
        if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &lane.client, &length) || lane.client <= 0 ||
            !sendAll(fd, &lane.seed, 1) || !receive(fd, &query, sizeof(query)) ||
            query.op != 7 || query.length || !sendAll(fd, &profile, sizeof(profile)) ||
            !jk::localChannel(fd, 15000))
            return false;
        lane.peer.reset(client.release());
        ++started;
        peakActive = std::max(peakActive, started - finished);
        std::fprintf(stderr, "MUX_ACTIVE slot=%u client=%d seed=%u live=%u offset=%u\n",
                     started, lane.client, lane.seed, started - finished, (started - 1) * stride);
        std::fflush(stderr);
        return true;
    }

    bool cancel(unsigned i) {
        auto &lane = lanes[i];
        if (lane.pending)
            return false;
        lane.peer.reset();
        const Frame stop{i + 1, lane.next, 0};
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
        if (lane.pending || lane.next >= 8193)
            return false;
        if (!receive(lane.peer.fd(), &h, sizeof(h)) ||
            !h.allowed() || h.length > usable - sizeof(Frame) - sizeof(h))
            return cancel(i);
        const Frame f{i + 1, lane.next, static_cast<uint32_t>(sizeof(h) + h.length)};
        std::memcpy(buffer, &f, sizeof(f));
        std::memcpy(buffer + sizeof(f), &h, sizeof(h));
        if (!receive(lane.peer.fd(), buffer + sizeof(f) + sizeof(h), h.length))
            return cancel(i);
        if (!sendAll(host, buffer, sizeof(f) + f.length))
            return false;
        lane.up += f.length;
        lane.staged += sizeof(f) + f.length;
        lane.pending = h.op;
        if (h.op == 5 || h.op == 8) {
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
        if (!receive(host, &f, sizeof(f)) || !f.slot || f.slot > count ||
            f.length > 8 * (65536 + 49))
            return false;
        auto &lane = lanes[f.slot - 1];
        if (!lane.pending || f.seq != lane.next || !inFlight || (f.length == 0) != (lane.pending == cancelOp))
            return false;
        auto *buffer = base(f.slot - 1);
        bool writable = true;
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
        --inFlight;
        if (lane.pending == 6 || lane.pending == cancelOp) {
            lane.peer.reset();
            ++finished;
            cancellations += lane.pending == cancelOp;
            std::fprintf(stderr, "%s slot=%u client=%d frames=%u up=%llu down=%llu staged=%llu overlapping=%u after_cancel=%u\n",
                         lane.pending == 6 ? "MUX_DONE" : "MUX_CANCEL",
                         f.slot, lane.client, lane.next, lane.up, lane.down, lane.staged, lane.overlapping, lane.afterCancel);
            std::memset(buffer, 0, usable);
        } else if (!writable) {
            // 应用在 GPU 回读期间退出，先读完整条应答再取消本队列。
            lane.pending = 0;
            return cancel(f.slot - 1);
        }
        lane.pending = 0;
        return true;
    }

public:
    bool run(int connection, uint64_t entry, unsigned sessions) {
        count = sessions;
        host = connection;
        if (!connectBackend())
            return false;
        io_service_t port = IO_OBJECT_NULL;
        const auto id = deviceID(&port);
        const bool opened = port && id == entry && mapping.open(port, JK_ACCEL_CONNECTION);
        if (port)
            IOObjectRelease(port);
        if (!opened)
            return false;
        for (unsigned i = 0; i < JK_WINDOW_SIZE; ++i)
            if (mapping.data()[i])
                return false;
        for (unsigned i = 0; i < limit; ++i)
            std::memset(base(i) + usable, 0xA0 + i, stride - usable);
        if (!channel.start(entry))
            return false;
        std::fprintf(stderr, "MUX_READY pid=%d entry=%llu type=%u abi=%u bytes=%u stride=%u slots=%u\n",
                     getpid(), entry, JK_ACCEL_CONNECTION, JK_ABI, JK_WINDOW_SIZE, stride, count);
        std::fflush(stderr);
        while (finished < count) {
            pollfd events[limit + 2] = {{host, POLLIN, 0}, {channel.listener.fd(), POLLIN, 0}};
            for (unsigned i = 0; i < count; ++i)
                events[i + 2] = {lanes[i].pending ? -1 : lanes[i].peer.fd(), POLLIN, 0};
            const int ready = poll(events, count + 2, 60000);
            if (ready < 0 && errno == EINTR)
                continue;
            if (ready <= 0 || (events[0].revents && (!(events[0].revents & POLLIN) || !answer())))
                return false;
            if (events[1].revents && (!(events[1].revents & POLLIN) || !acceptOne()))
                return false;
            for (unsigned i = 0; i < count; ++i)
                if (events[i + 2].revents &&
                    !(events[i + 2].revents & POLLIN ? request(i) : cancel(i)))
                    return false;
            if (!guarded())
                return false;
        }
        if (inFlight)
            return false;
        std::memset(mapping.data(), 0, JK_WINDOW_SIZE);
        if (!mapping.close())
            return false;
        std::fprintf(stderr, "MUX_CLOSED active=%u inflight=%u queries=%u guards=1 released=1\n",
                     peakActive, peakFlight, channel.queries);
        return true;
    }
};
