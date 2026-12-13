#include "Catalog.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void snapshot(io_connect_t handle) {
    JKAccessSnapshot info = {0};
    size_t length = sizeof(info);
    kern_return_t status = IOConnectCallStructMethod(handle, JK_CATALOG_SNAPSHOT, NULL, 0, &info, &length);
    if (status || length != sizeof(info) || info.version != JK_ACCESS_VERSION ||
        info.used > JK_ACCESS_LIMIT || info.reserved) {
        printf("{\"error\":%u,\"size\":%zu}\n", (unsigned)status, length);
        fflush(stdout);
        return;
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

int main(int argc, char **argv) {
    if (argc != 2)
        return 2;
    unsigned type = !strcmp(argv[1], "attach") ? JK_ATTACH_ONLY :
                    !strcmp(argv[1], "iokit") ? JK_PUBLISH_IOKIT :
                    !strcmp(argv[1], "display") ? JK_PUBLISH_DISPLAY : 0;
#if JK_SYSTEM_TRIAL
    if (!strcmp(argv[1], "trial"))
        type = JK_PUBLISH_METAL;
    if (!strcmp(argv[1], "trial-display"))
        type = JK_PUBLISH_METAL_DISPLAY;
#endif
#if JK_SYSTEM_SERVICE
    if (!strcmp(argv[1], "serve-display"))
        type = JK_PUBLISH_METAL_DISPLAY;
#endif
    if (!type)
        return 2;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_CATALOG));
    if (!service) {
        fprintf(stderr, "CATALOG_MISSING\n");
        return 3;
    }
    alarm(type == JK_PUBLISH_METAL || type == JK_PUBLISH_METAL_DISPLAY ? 8 : 90);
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
        if (stop == 'P' && type == JK_PUBLISH_METAL_DISPLAY) {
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
