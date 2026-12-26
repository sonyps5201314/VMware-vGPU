/*
 * kern.hv_vmm_present in a VMware VM, without Lilu and RestrictEvents: 0 to every process but
 * macOS's two updaters, which upstream's rgfx_vm_present.h names (softwareupdated asks Apple's
 * servers, which offer a VM's Mac every update and a Mac with a T2 chip none; UpdateBrainService
 * refuses to prepare an update for a Mac it doesn't run on otherwise). Apple ID's akd among others
 * asks too, and signing in fails where it reads 1.
 *
 * The sysctl's handler has no name in the kernel's symbol table, so Graft can't route it; what it
 * calls has one: it answers bit 63 of cpuid_features(), CPUID.1:ECX's hypervisor bit (xnu-12377,
 * macOS 26.7.5: `call _cpuid_features; shr rax, 63`). cpuid_features is routed, and the call that
 * returns into the handler, found by its address once at start, has the bit cleared unless the
 * process is an updater; every other call of it in the kernel gets the answer it got before.
 * In the installer or recovery nothing is routed: every process there sees the VM, as
 * RestrictEvents' sbvmm had it. Upstream hides the VM another way (reims-util swaps the names of
 * kern.hv_vmm_present and kern.hibernatecount), which on this guest fails the boot at
 * `mount -P 2` (evidence/2026-12-23/apple-id).
 */

#include <sys/types.h>
#include <sys/param.h>
#include <sys/proc.h>
#include <sys/sysctl.h>

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/libkern.h>
#include <pexpert/pexpert.h>

#include <graft/Graft.h>

#include "ReimsVmwarePci.hpp"
#include "rgfx_vm_present.h"

namespace {

constexpr const char *kClient = "local.vmware-vgpu.ReimsVmwarePci";
// CPUID.1:ECX bit 31, the hypervisor's: cpuid_features() keeps ECX in its upper half.
constexpr uint64_t kFeatureVmm = 1ull << 63;
// The bytes of the handler searched for its call of cpuid_features (the whole handler is 43).
constexpr size_t kHandlerScan = 64;
// The most oids under kern walked to find the sysctl's (kern has about 300).
constexpr unsigned kMostOids = 4096;

using t_cpuid_features = uint64_t (*)();
// proc_best_name(proc_t) -> the longer of the names the kernel keeps of a process (rgfx_vm_present.h),
// which the kernel doesn't export to kexts: Graft looks it up, as RgfxGate does.
using t_best_name = const char *(*)(proc_t);

// Graft writes the original as a void * (Graft.h), converted where it is called.
void *gOrgCpuidFeatures;
t_best_name gBestName;
// Where cpuid_features returns to in kern.hv_vmm_present's handler.
uintptr_t gHandlerReturn;

uint64_t cpuidFeatures()
{
	const uint64_t features = reinterpret_cast<t_cpuid_features>(gOrgCpuidFeatures)();
	// Graft's route jumps here from cpuid_features' first bytes: the return address is the caller's.
	if (__builtin_expect(reinterpret_cast<uintptr_t>(__builtin_return_address(0)) != gHandlerReturn, 1))
		return features;
	char name[kRgfxProcName] = {};
	if (const proc_t self = proc_self()) {
		strlcpy(name, gBestName(self), sizeof(name));
		proc_rele(self);
	}
	return rgfx_sees_vm(name) ? features : features & ~kFeatureVmm;
}

bool bootArg(const char *name)
{
	char value[64];
	return PE_parse_boot_argn(name, value, sizeof(value));
}

// Whether this boot is the installer's or recovery's: a RAM disk the booter left (boot-ramdmg-extents
// on /chosen), or a root the boot arguments give as a disk image. Lilu tells the same.
bool installerOrRecovery()
{
	bool ramDisk = false;
	if (IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane)) {
		ramDisk = chosen->getProperty("boot-ramdmg-extents") != nullptr;
		chosen->release();
	}
	return ramDisk || bootArg("rp0") || bootArg("rp") || bootArg("container-dmg") || bootArg("root-dmg") ||
	       bootArg("auth-root-dmg");
}

struct sysctl_oid *vmPresentOid()
{
	uint64_t kern = 0;
	if (!graft_kernel_symbol(kClient, "_sysctl__kern_children", &kern) || kern == 0)
		return nullptr;
	unsigned walked = 0;
	struct sysctl_oid *oid;
	SLIST_FOREACH(oid, reinterpret_cast<struct sysctl_oid_list *>(kern), oid_link)
	{
		if (rgfx_is_vm_present(oid->oid_name))
			return oid;
		if (++walked == kMostOids)
			break;
	}
	return nullptr;
}

// The address after the first `call rel32` to `target` in the first kHandlerScan bytes of `code`, or 0.
uintptr_t returnFromCall(const uint8_t *code, uint64_t target)
{
	const uintptr_t start = reinterpret_cast<uintptr_t>(code);
	for (size_t i = 0; i + 5 <= kHandlerScan; i++) {
		if (code[i] != 0xe8)
			continue;
		int32_t displacement;
		memcpy(&displacement, code + i + 1, sizeof(displacement));
		const uintptr_t next = start + i + 5;
		// Two's-complement: a negative displacement wraps the unsigned sum back.
		if (next + static_cast<uintptr_t>(static_cast<intptr_t>(displacement)) == target)
			return next;
	}
	return 0;
}

void refuse(const char *reason)
{
	IOLog("ReimsVmware: kern.hv_vmm_present not routed (%s): every process sees the VM\n", reason);
	graft_client_state(kClient, "refused", reason);
}

} // namespace

void reimsInstallVmPresent()
{
	if (installerOrRecovery()) {
		IOLog("ReimsVmware: installer or recovery: every process sees the VM\n");
		return;
	}
	if (!graft_client_ready(kClient)) {
		refuse("Graft is not active");
		return;
	}
	struct sysctl_oid *const oid = vmPresentOid();
	uint64_t features = 0;
	uint64_t best = 0;
	if (oid == nullptr || oid->oid_handler == nullptr) {
		refuse("no kern.hv_vmm_present");
		return;
	}
	if (!graft_kernel_symbol(kClient, "_cpuid_features", &features) ||
	    !graft_kernel_symbol(kClient, "_proc_best_name", &best))
		return; // Graft's state names the symbol.
	gHandlerReturn = returnFromCall(reinterpret_cast<const uint8_t *>(oid->oid_handler), features);
	if (gHandlerReturn == 0) {
		refuse("kern.hv_vmm_present's handler calls no cpuid_features");
		return;
	}
	gBestName = reinterpret_cast<t_best_name>(best);
	const graft_route_request request[] = {
	    {"_cpuid_features", reinterpret_cast<void *>(cpuidFeatures), &gOrgCpuidFeatures},
	};
	if (!graft_route_kernel(kClient, request, 1)) {
		IOLog("ReimsVmware: kern.hv_vmm_present not routed (Graft refused cpuid_features): every "
		      "process sees the VM\n");
		return; // Graft's state gives the reason.
	}
	graft_client_log(kClient, "kern.hv_vmm_present: 1 to macOS's updaters, 0 to the rest");
	IOLog("ReimsVmware: kern.hv_vmm_present answers 1 to macOS's updaters, 0 to the rest\n");
}
