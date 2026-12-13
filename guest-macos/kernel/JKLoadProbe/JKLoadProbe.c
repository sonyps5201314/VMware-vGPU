#include <mach/kmod.h>
#include <libkern/libkern.h>

static kern_return_t probe_start(kmod_info_t *info, void *data)
{
    (void)info;
    (void)data;
    printf("JKLoadProbe 1.0.0 start\n");
    return KERN_SUCCESS;
}

static kern_return_t probe_stop(kmod_info_t *info, void *data)
{
    (void)info;
    (void)data;
    printf("JKLoadProbe 1.0.0 stop\n");
    return KERN_SUCCESS;
}

extern kmod_start_func_t _start;
extern kmod_stop_func_t _stop;
KMOD_EXPLICIT_DECL(local.jk.JKLoadProbe, "1.0.0", _start, _stop)
kmod_start_func_t *_realmain = probe_start;
kmod_stop_func_t *_antimain = probe_stop;
int _kext_apple_cc = __APPLE_CC__;
