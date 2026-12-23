; Auto-generated x64 trampolines: each wtsapi32 export tail-jumps to the real function,
; whose address shim.cpp resolves into g_real[] at load (GetProcAddress on System32 wtsapi32).
; A bare jmp preserves all registers and the stack, so signatures do not matter.
EXTERN g_real:QWORD
.code
WTSCloseServer PROC
    jmp qword ptr [g_real + 0]
WTSCloseServer ENDP
WTSConnectSessionA PROC
    jmp qword ptr [g_real + 8]
WTSConnectSessionA ENDP
WTSConnectSessionW PROC
    jmp qword ptr [g_real + 16]
WTSConnectSessionW ENDP
WTSCreateListenerA PROC
    jmp qword ptr [g_real + 24]
WTSCreateListenerA ENDP
WTSCreateListenerW PROC
    jmp qword ptr [g_real + 32]
WTSCreateListenerW ENDP
WTSDisconnectSession PROC
    jmp qword ptr [g_real + 40]
WTSDisconnectSession ENDP
WTSEnableChildSessions PROC
    jmp qword ptr [g_real + 48]
WTSEnableChildSessions ENDP
WTSEnumerateListenersA PROC
    jmp qword ptr [g_real + 56]
WTSEnumerateListenersA ENDP
WTSEnumerateListenersW PROC
    jmp qword ptr [g_real + 64]
WTSEnumerateListenersW ENDP
WTSEnumerateProcessesA PROC
    jmp qword ptr [g_real + 72]
WTSEnumerateProcessesA ENDP
WTSEnumerateProcessesExA PROC
    jmp qword ptr [g_real + 80]
WTSEnumerateProcessesExA ENDP
WTSEnumerateProcessesExW PROC
    jmp qword ptr [g_real + 88]
WTSEnumerateProcessesExW ENDP
WTSEnumerateProcessesW PROC
    jmp qword ptr [g_real + 96]
WTSEnumerateProcessesW ENDP
WTSEnumerateServersA PROC
    jmp qword ptr [g_real + 104]
WTSEnumerateServersA ENDP
WTSEnumerateServersW PROC
    jmp qword ptr [g_real + 112]
WTSEnumerateServersW ENDP
WTSEnumerateSessionsA PROC
    jmp qword ptr [g_real + 120]
WTSEnumerateSessionsA ENDP
WTSEnumerateSessionsExA PROC
    jmp qword ptr [g_real + 128]
WTSEnumerateSessionsExA ENDP
WTSEnumerateSessionsExW PROC
    jmp qword ptr [g_real + 136]
WTSEnumerateSessionsExW ENDP
WTSEnumerateSessionsW PROC
    jmp qword ptr [g_real + 144]
WTSEnumerateSessionsW ENDP
WTSFreeMemory PROC
    jmp qword ptr [g_real + 152]
WTSFreeMemory ENDP
WTSFreeMemoryExA PROC
    jmp qword ptr [g_real + 160]
WTSFreeMemoryExA ENDP
WTSFreeMemoryExW PROC
    jmp qword ptr [g_real + 168]
WTSFreeMemoryExW ENDP
WTSGetChildSessionId PROC
    jmp qword ptr [g_real + 176]
WTSGetChildSessionId ENDP
WTSGetListenerSecurityA PROC
    jmp qword ptr [g_real + 184]
WTSGetListenerSecurityA ENDP
WTSGetListenerSecurityW PROC
    jmp qword ptr [g_real + 192]
WTSGetListenerSecurityW ENDP
WTSIsChildSessionsEnabled PROC
    jmp qword ptr [g_real + 200]
WTSIsChildSessionsEnabled ENDP
WTSLogoffSession PROC
    jmp qword ptr [g_real + 208]
WTSLogoffSession ENDP
WTSOpenServerA PROC
    jmp qword ptr [g_real + 216]
WTSOpenServerA ENDP
WTSOpenServerExA PROC
    jmp qword ptr [g_real + 224]
WTSOpenServerExA ENDP
WTSOpenServerExW PROC
    jmp qword ptr [g_real + 232]
WTSOpenServerExW ENDP
WTSOpenServerW PROC
    jmp qword ptr [g_real + 240]
WTSOpenServerW ENDP
WTSQueryListenerConfigA PROC
    jmp qword ptr [g_real + 248]
WTSQueryListenerConfigA ENDP
WTSQueryListenerConfigW PROC
    jmp qword ptr [g_real + 256]
WTSQueryListenerConfigW ENDP
WTSQuerySessionInformationA PROC
    jmp qword ptr [g_real + 264]
WTSQuerySessionInformationA ENDP
WTSQuerySessionInformationW PROC
    jmp qword ptr [g_real + 272]
WTSQuerySessionInformationW ENDP
WTSQueryUserConfigA PROC
    jmp qword ptr [g_real + 280]
WTSQueryUserConfigA ENDP
WTSQueryUserConfigW PROC
    jmp qword ptr [g_real + 288]
WTSQueryUserConfigW ENDP
WTSQueryUserToken PROC
    jmp qword ptr [g_real + 296]
WTSQueryUserToken ENDP
WTSRegisterSessionNotification PROC
    jmp qword ptr [g_real + 304]
WTSRegisterSessionNotification ENDP
WTSRegisterSessionNotificationEx PROC
    jmp qword ptr [g_real + 312]
WTSRegisterSessionNotificationEx ENDP
WTSSendMessageA PROC
    jmp qword ptr [g_real + 320]
WTSSendMessageA ENDP
WTSSendMessageW PROC
    jmp qword ptr [g_real + 328]
WTSSendMessageW ENDP
WTSSetListenerSecurityA PROC
    jmp qword ptr [g_real + 336]
WTSSetListenerSecurityA ENDP
WTSSetListenerSecurityW PROC
    jmp qword ptr [g_real + 344]
WTSSetListenerSecurityW ENDP
WTSSetRenderHint PROC
    jmp qword ptr [g_real + 352]
WTSSetRenderHint ENDP
WTSSetSessionInformationA PROC
    jmp qword ptr [g_real + 360]
WTSSetSessionInformationA ENDP
WTSSetSessionInformationW PROC
    jmp qword ptr [g_real + 368]
WTSSetSessionInformationW ENDP
WTSSetUserConfigA PROC
    jmp qword ptr [g_real + 376]
WTSSetUserConfigA ENDP
WTSSetUserConfigW PROC
    jmp qword ptr [g_real + 384]
WTSSetUserConfigW ENDP
WTSShutdownSystem PROC
    jmp qword ptr [g_real + 392]
WTSShutdownSystem ENDP
WTSStartRemoteControlSessionA PROC
    jmp qword ptr [g_real + 400]
WTSStartRemoteControlSessionA ENDP
WTSStartRemoteControlSessionW PROC
    jmp qword ptr [g_real + 408]
WTSStartRemoteControlSessionW ENDP
WTSStopRemoteControlSession PROC
    jmp qword ptr [g_real + 416]
WTSStopRemoteControlSession ENDP
WTSTerminateProcess PROC
    jmp qword ptr [g_real + 424]
WTSTerminateProcess ENDP
WTSUnRegisterSessionNotification PROC
    jmp qword ptr [g_real + 432]
WTSUnRegisterSessionNotification ENDP
WTSUnRegisterSessionNotificationEx PROC
    jmp qword ptr [g_real + 440]
WTSUnRegisterSessionNotificationEx ENDP
WTSVirtualChannelClose PROC
    jmp qword ptr [g_real + 448]
WTSVirtualChannelClose ENDP
WTSVirtualChannelOpen PROC
    jmp qword ptr [g_real + 456]
WTSVirtualChannelOpen ENDP
WTSVirtualChannelOpenEx PROC
    jmp qword ptr [g_real + 464]
WTSVirtualChannelOpenEx ENDP
WTSVirtualChannelPurgeInput PROC
    jmp qword ptr [g_real + 472]
WTSVirtualChannelPurgeInput ENDP
WTSVirtualChannelPurgeOutput PROC
    jmp qword ptr [g_real + 480]
WTSVirtualChannelPurgeOutput ENDP
WTSVirtualChannelQuery PROC
    jmp qword ptr [g_real + 488]
WTSVirtualChannelQuery ENDP
WTSVirtualChannelRead PROC
    jmp qword ptr [g_real + 496]
WTSVirtualChannelRead ENDP
WTSVirtualChannelWrite PROC
    jmp qword ptr [g_real + 504]
WTSVirtualChannelWrite ENDP
WTSWaitSystemEvent PROC
    jmp qword ptr [g_real + 512]
WTSWaitSystemEvent ENDP
END
