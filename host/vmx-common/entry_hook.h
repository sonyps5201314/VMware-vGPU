// entry_hook.h：vmx-loader（Detours 导入表注入，主）与 vmx-shim（wtsapi32 侧载，兜底）共用——在 DllMain 里
// 用 Detours 挂住主 exe 的入口点，让"起后端"（加载 Reims 库、给 vmx 打补丁、起服务线程）在主线程上、vmx
// 自己的代码一行都还没跑之前同步做完。
//
// 为什么不在 DllMain 里直接做、也不交给 DllMain 起的线程：DllMain 持着加载器锁，不能再加载 reims_vgpu_c.dll
// 与 reims_vmx.dll；交给线程则要等加载器锁放开才跑，而锁一放开主线程也进了 vmx 入口，两者并行，补丁（时钟
// PANIC、SVGA MSI 等）就成了和 vmx 主线程赛跑。挂入口则次序是确定的：静态依赖（本 DLL）的 DllMain 先于
// exe 入口执行（此时装钩子），入口被调时加载器锁已放开、vmx 的 CRT 初始化与 main 都还没开始。
#pragma once

#include <windows.h>

#include "detours.h"

namespace vmxhost {

// exe 入口（CRT 的 wWinMainCRTStartup 等）：kernel32 的 BaseThreadInitThunk 以 PEB 为参调它。
using ExeEntryFn = int(WINAPI *)(void *);

inline ExeEntryFn g_exe_entry;     // 挂上后指向 Detours 的跳板（原入口）
inline void (*g_before_entry)();   // 入口被调时先跑的

inline int WINAPI ExeEntryDetour(void *arg) {
	if (g_before_entry) {
		g_before_entry();
	}
	return g_exe_entry(arg);
}

// 在 DllMain(DLL_PROCESS_ATTACH)、且本 DLL 是随进程初始化静态加载的（lpReserved 非空）时调：挂主 exe 的
// 入口，入口被调时先在主线程上跑 before()，再进原入口。返回 NO_ERROR 即挂上，否则是 Detours/Win32 错误码。
inline LONG HookExeEntry(void (*before)()) {
	g_exe_entry = reinterpret_cast<ExeEntryFn>(DetourGetEntryPoint(nullptr));
	if (!g_exe_entry) {
		DWORD e = GetLastError();
		return e ? static_cast<LONG>(e) : ERROR_INVALID_EXE_SIGNATURE;
	}
	g_before_entry = before;
	LONG e = DetourTransactionBegin();
	if (e != NO_ERROR) {
		return e;
	}
	// 进程初始化期间只有主线程会执行 exe 代码（且它此刻正在本 DllMain 里），不必 DetourUpdateThread。
	e = DetourAttach(reinterpret_cast<void **>(&g_exe_entry), reinterpret_cast<void *>(ExeEntryDetour));
	if (e != NO_ERROR) {
		DetourTransactionAbort();
		return e;
	}
	return DetourTransactionCommit();
}

} // namespace vmxhost
