#include "Catalog.h"
#include <IOKit/IOKitLib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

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
    int stop = getchar();
#if JK_SYSTEM_SERVICE
    while (stop == 'P' && type == JK_PUBLISH_METAL_DISPLAY) {
        alarm(15);
        puts("CATALOG_ACTIVE");
        fflush(stdout);
        stop = getchar();
    }
#endif
    result = IOServiceClose(handle);
    printf("CATALOG_CLOSED status=%u\n", result);
    return result || (stop != 'Q' && stop != EOF) ? 5 : 0;
}
