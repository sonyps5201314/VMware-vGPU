#include <mach/kmod.h>

extern kmod_start_func_t _start;
extern kmod_stop_func_t _stop;
KMOD_EXPLICIT_DECL(local.vmware-vgpu.ReimsVmwarePci, "1.0.0", _start, _stop)
kmod_start_func_t *_realmain = 0;
kmod_stop_func_t *_antimain = 0;
int _kext_apple_cc = __APPLE_CC__;
