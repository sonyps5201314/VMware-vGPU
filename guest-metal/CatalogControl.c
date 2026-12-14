#include "Catalog.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void snapshot(io_connect_t handle) {
    JKAccessSnapshot info = {0};
    size_t length = JK_ACCESS_PAGE_BYTES;
    kern_return_t status = IOConnectCallStructMethod(handle, JK_CATALOG_SNAPSHOT, NULL, 0, &info, &length);
    if (status || length != JK_ACCESS_PAGE_BYTES || info.version != JK_ACCESS_VERSION ||
        info.used > JK_ACCESS_LIMIT || info.reserved) {
        printf("{\"error\":%u,\"size\":%zu}\n", (unsigned)status, length);
        fflush(stdout);
        return;
    }
    for (uint32_t start = JK_ACCESS_PAGE; start < info.used; start += JK_ACCESS_PAGE) {
        JKAccessSnapshot next = {0};
        length = JK_ACCESS_PAGE_BYTES;
        status = IOConnectCallStructMethod(handle, JK_CATALOG_SNAPSHOT + start / JK_ACCESS_PAGE,
                                           NULL, 0, &next, &length);
        if (status || length != JK_ACCESS_PAGE_BYTES || memcmp(&next, &info, JK_ACCESS_HEADER_BYTES)) {
            printf("{\"error\":%u,\"size\":%zu,\"offset\":%u}\n", (unsigned)status, length, start);
            fflush(stdout);
            return;
        }
        memcpy(info.rows + start, next.rows, JK_ACCESS_PAGE * sizeof(JKAccessRecord));
    }
    printf("{\"version\":%u,\"entry\":%llu,\"mode\":%u,\"events\":%u,\"pending\":%u,"
           "\"pipe_attempts\":%u,\"dropped\":%u,\"rows\":[",
           info.version, info.entry, info.mode, info.events, info.pending, info.pipes, info.dropped);
    for (uint32_t i = 0; i < info.used; ++i) {
        const JKAccessRecord *r = &info.rows[i];
        printf("%s{\"pid\":%u,\"kind\":%u,\"key\":%u,\"result\":%u,\"first\":%u,\"count\":%u}",
               i ? "," : "", r->pid, r->kind, r->key, r->result, r->first, r->count);
    }
    puts("]}");
    fflush(stdout);
}

#if JK_BOOT_DISPLAY
#include <fcntl.h>
#include <libproc.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>

static uint64_t micros(void) {
    struct timeval now;
    gettimeofday(&now, NULL);
    return (uint64_t)now.tv_sec * 1000000 + now.tv_usec;
}

static pid_t firstServer;
static uint64_t serverStart;

static int serverChanged(void) {
    if (!firstServer)
        return 0;
    struct proc_bsdinfo info = {};
    if (proc_pidinfo(firstServer, PROC_PIDTBSDINFO, 0, &info, sizeof(info)) != sizeof(info))
        return 1;
    return info.pbi_uid != 88 ||
        (uint64_t)info.pbi_start_tvsec * 1000000 + info.pbi_start_tvusec != serverStart;
}

static void mark(const char *step) {
    pid_t pids[2048];
    int n = proc_listallpids(pids, sizeof(pids));
    printf("{\"phase\":\"%s\",\"time_us\":%llu,\"process_count\":%d,\"ws\":[", step, micros(), n);
    unsigned count = 0;
    for (int i = 0; i < n && (size_t)i < sizeof(pids) / sizeof(pids[0]); ++i) {
        char name[128] = {};
        if (proc_name(pids[i], name, sizeof(name)) <= 0 || strcmp(name, "WindowServer"))
            continue;
        struct proc_bsdinfo details = {};
        if (proc_pidinfo(pids[i], PROC_PIDTBSDINFO, 0, &details, sizeof(details)) != sizeof(details))
            continue;
        if (JK_BOOT_DISPLAY == 8 && !firstServer && details.pbi_uid == 88) {
            firstServer = pids[i];
            serverStart = (uint64_t)details.pbi_start_tvsec * 1000000 + details.pbi_start_tvusec;
        }
        printf("%s{\"pid\":%d,\"uid\":%u,\"start_us\":%llu}", count++ ? "," : "", pids[i],
               details.pbi_uid, (uint64_t)details.pbi_start_tvsec * 1000000 + details.pbi_start_tvusec);
    }
    puts("]}");
}

int main(void) {
    if (geteuid() || getppid() != 1)
        return 2;
    const int metal = JK_BOOT_DISPLAY >= 3 && JK_BOOT_DISPLAY <= 8;
    const int deferred = JK_BOOT_DISPLAY >= 6;
    const unsigned startup = deferred ? 480u : metal ? 240u : 60u;
    alarm(startup + 30);
    // 输出文件同时是一次性标记。即使下次开机前还没来得及清理，也不会再次发布。
    const char *path = "/Library/Application Support/local.jk.JKBootDisplay/boot.ndjson";
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
        return 3;
    if (fd != STDOUT_FILENO)
        close(fd);
    setbuf(stdout, NULL);
    char uuid[64] = {};
    size_t length = sizeof(uuid);
    if (sysctlbyname("kern.bootsessionuuid", uuid, &length, NULL, 0) || !length || length >= sizeof(uuid))
        return 4;
    printf("{\"boot\":\"%s\",\"pid\":%d,\"parent\":%d,\"uid\":%u}\n", uuid, getpid(), getppid(), geteuid());
    mark("begin");
    io_connect_t handle = IO_OBJECT_NULL;
    kern_return_t status = kIOReturnNotReady;
    // JKVgpuMetal 只挂接，不参与匹配。目录驱动会沿 IOService 树核对后端和 framebuffer。
    for (unsigned i = 0; i < 600; ++i) {
        io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_CATALOG));
        if (service) {
            const uint64_t start = micros();
            const unsigned type = JK_BOOT_DISPLAY == 8 ? JK_CONTROL_METAL :
                JK_BOOT_DISPLAY == 6 ? JK_STAGE_METAL :
                JK_BOOT_DISPLAY == 7 ? JK_REMATCH_METAL : JK_BOOT_DISPLAY == 5 ? JK_PUBLISH_SURFACES :
                JK_BOOT_DISPLAY == 4 ? JK_PUBLISH_PIPE : metal ? JK_PUBLISH_PCI_METAL :
                JK_BOOT_DISPLAY == 2 ? JK_PUBLISH_PCI_DISPLAY : JK_PUBLISH_DISPLAY;
            status = IOServiceOpen(service, mach_task_self(), type, &handle);
            IOObjectRelease(service);
            printf("{\"attempt\":%u,\"begin_us\":%llu,\"end_us\":%llu,\"status\":%u}\n",
                   i, start, micros(), (unsigned)status);
            if (status != kIOReturnNotReady)
                break;
        }
        usleep(25000);
    }
    if (status != KERN_SUCCESS || !handle) {
        printf("{\"open_failed\":%u,\"time_us\":%llu}\n", (unsigned)status, micros());
        return 5;
    }
#if defined(JK_BOOT_OUTPUT)
    status = IOConnectCallScalarMethod(handle, JK_CATALOG_OUTPUT, NULL, 0, NULL, NULL);
    printf("{\"output_status\":%u,\"time_us\":%llu}\n", (unsigned)status, micros());
    if (status != kIOReturnSuccess) {
        IOServiceClose(handle);
        return 8;
    }
#endif
#if defined(JK_BOOT_OWNER)
    const uint64_t owner = JK_BOOT_OWNER;
    status = IOConnectCallScalarMethod(handle, JK_CATALOG_BOOT_OWNER, &owner, 1, NULL, NULL);
    printf("{\"owner_status\":%u,\"owner_uid\":%llu,\"time_us\":%llu}\n",
           (unsigned)status, owner, micros());
    if (status != KERN_SUCCESS) {
        IOServiceClose(handle);
        return 7;
    }
#endif
    mark("published");
    snapshot(handle);
    struct timespec last = {};
    unsigned missed = 0;
    int claimed = 0;
    int renewed = 0;
    int transactions = 0;
    for (unsigned i = 0; i < startup || claimed; ++i) {
        sleep(1);
        int done = metal && access("/Library/Application Support/local.jk.JKBootDisplay/done", F_OK) == 0;
        // 图形服务退出后立即撤销本次发布，避免替代进程反复使用相同节点。
        if (JK_BOOT_DISPLAY == 8 && serverChanged()) {
            printf("{\"server_exit\":%d,\"time_us\":%llu}\n", firstServer, micros());
            mark("observe");
            snapshot(handle);
            break;
        }
        if (metal) {
            struct stat value = {};
            if (!lstat("/Library/Application Support/local.jk.JKBootDisplay/live", &value) &&
                S_ISREG(value.st_mode) && value.st_uid == 0 &&
                (last.tv_sec != value.st_mtimespec.tv_sec || last.tv_nsec != value.st_mtimespec.tv_nsec)) {
                last = value.st_mtimespec;
                if (deferred && !claimed && !renewed) {
                    printf("{\"staged_renewal\":true,\"time_us\":%llu}\n", micros());
                    renewed = 1;
                }
                if (!deferred || claimed) {
                    claimed = 1;
                    missed = 0;
                    alarm(30);
                }
            }
            // 桌面上线只续期。由控制进程在插件和图形后端均就绪时单独请求激活。
            if (renewed && !claimed && !done) {
                struct stat ready = {};
                if (!lstat("/Library/Application Support/local.jk.JKBootDisplay/ready", &ready) &&
                    S_ISDIR(ready.st_mode) && ready.st_uid == 0) {
                    status = IOConnectCallScalarMethod(handle, JK_CATALOG_ACTIVATE, NULL, 0, NULL, NULL);
                    printf("{\"activate\":%u,\"time_us\":%llu}\n", (unsigned)status, micros());
                    if (status != kIOReturnSuccess)
                        done = 1;
                    else {
                        claimed = 1;
                        alarm(30);
                    }
                }
            }
            if (JK_BOOT_DISPLAY == 8 && claimed && !done && !transactions) {
                struct stat signal = {};
                if (!lstat("/Library/Application Support/local.jk.JKBootDisplay/transactions", &signal) &&
                    S_ISDIR(signal.st_mode) && signal.st_uid == 0) {
                    status = IOConnectCallScalarMethod(handle, JK_CATALOG_TRANSACTIONS, NULL, 0, NULL, NULL);
                    printf("{\"transactions\":%u,\"time_us\":%llu}\n", (unsigned)status, micros());
                    if (status != kIOReturnSuccess)
                        done = 1;
                    else
                        transactions = 1;
                }
            }
            if (claimed && ++missed >= 20)
                done = 1;
        }
        if (i < 5 || (i < 240 && i % 5 == 4) || (JK_BOOT_DISPLAY == 8 && !firstServer) || done) {
            mark("observe");
            snapshot(handle);
        }
        if (done)
            break;
    }
    status = IOServiceClose(handle);
    printf("{\"closed\":%u,\"time_us\":%llu}\n", (unsigned)status, micros());
    return status ? 6 : 0;
}
#else
int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    unsigned type = !strcmp(argv[1], "attach") ? JK_ATTACH_ONLY :
                    !strcmp(argv[1], "iokit") ? JK_PUBLISH_IOKIT :
                    !strcmp(argv[1], "display") ? JK_PUBLISH_DISPLAY :
                    !strcmp(argv[1], "pci-display") ? JK_PUBLISH_PCI_DISPLAY : 0;
#if JK_SYSTEM_TRIAL
    if (!strcmp(argv[1], "trial"))
        type = JK_PUBLISH_METAL;
    if (!strcmp(argv[1], "trial-display"))
        type = JK_PUBLISH_METAL_DISPLAY;
#endif
#if JK_SYSTEM_SERVICE
    if (!strcmp(argv[1], "serve-display"))
        type = JK_PUBLISH_METAL_DISPLAY;
    if (!strcmp(argv[1], "serve-pci"))
        type = JK_PUBLISH_PCI_METAL;
    if (!strcmp(argv[1], "serve-pipe"))
        type = JK_PUBLISH_PIPE;
    if (!strcmp(argv[1], "serve-surfaces"))
        type = JK_PUBLISH_SURFACES;
    if (!strcmp(argv[1], "stage-metal"))
        type = JK_STAGE_METAL;
    if (!strcmp(argv[1], "rematch-metal"))
        type = JK_REMATCH_METAL;
    if (!strcmp(argv[1], "control-metal"))
        type = JK_CONTROL_METAL;
#endif
    if (!type)
        return 2;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_CATALOG));
    if (!service) {
        fprintf(stderr, "CATALOG_MISSING\n");
        return 3;
    }
    const int systemDisplay = type == JK_PUBLISH_METAL_DISPLAY || type == JK_PUBLISH_PCI_METAL ||
                              type == JK_PUBLISH_PIPE || type == JK_PUBLISH_SURFACES ||
                              type == JK_STAGE_METAL || type == JK_REMATCH_METAL || type == JK_CONTROL_METAL;
    alarm(type == JK_PUBLISH_METAL || systemDisplay ? 8 : 90);
    io_connect_t handle = IO_OBJECT_NULL;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), type, &handle);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) {
        fprintf(stderr, "CATALOG_REJECT code=%u privileged=%d\n", result, result == kIOReturnNotPrivileged);
        return 4;
    }
    printf("CATALOG_OPEN pid=%d mode=%u\n", getpid(), type);
    fflush(stdout);
    int stop;
    for (;;) {
        stop = getchar();
        if (stop == 'S') {
            snapshot(handle);
            continue;
        }
#if JK_SYSTEM_SERVICE
        if (stop == 'A' && (type == JK_STAGE_METAL || type == JK_REMATCH_METAL || type == JK_CONTROL_METAL)) {
            kern_return_t activated = IOConnectCallScalarMethod(handle, JK_CATALOG_ACTIVATE, NULL, 0, NULL, NULL);
            printf("CATALOG_ACTIVATE status=%u\n",(unsigned)activated);
            fflush(stdout);
            continue;
        }
        if (stop == 'P' && systemDisplay) {
            alarm(15);
            puts("CATALOG_ACTIVE");
            fflush(stdout);
            continue;
        }
#endif
        break;
    }
    result = IOServiceClose(handle);
    printf("CATALOG_CLOSED status=%u\n", result);
    return result || (stop != 'Q' && stop != EOF) ? 5 : 0;
}
#endif
