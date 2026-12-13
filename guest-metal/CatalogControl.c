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
    if (!type)
        return 2;
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(JK_CATALOG));
    if (!service) {
        fprintf(stderr, "CATALOG_MISSING\n");
        return 3;
    }
    alarm(90);
    io_connect_t handle = IO_OBJECT_NULL;
    kern_return_t result = IOServiceOpen(service, mach_task_self(), type, &handle);
    IOObjectRelease(service);
    if (result != KERN_SUCCESS) {
        fprintf(stderr, "CATALOG_REJECT code=%u privileged=%d\n", result, result == kIOReturnNotPrivileged);
        return 4;
    }
    printf("CATALOG_OPEN pid=%d mode=%u\n", getpid(), type);
    fflush(stdout);
    const int stop = getchar();
    result = IOServiceClose(handle);
    printf("CATALOG_CLOSED status=%u\n", result);
    return result || (stop != 'Q' && stop != EOF) ? 5 : 0;
}
