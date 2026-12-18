### SceSysmodule (NID 0x3fcf19d, 3)
sceSysmoduleIsLoaded, sceSysmoduleLoadModule, sceSysmoduleUnloadModule

### SceRtcUser (NID 0x6704d3c6, 3)
sceRtcGetCurrentClockLocalTime, sceRtcGetCurrentTick, sceRtcGetTime64_t

### SceAppUtil (NID 0x48e01d74, 10)
sceAppUtilDrmClose, sceAppUtilDrmOpen, sceAppUtilInit, sceAppUtilSaveDataDataRemove, sceAppUtilSaveDataDataSave, sceAppUtilSaveDataMount, sceAppUtilSaveDataSlotGetParam, sceAppUtilSaveDataSlotSearch, sceAppUtilSaveDataUmount, sceAppUtilShutdown

### SceAppMgrUser (NID 0xa6605d6f, 2)
_sceAppMgrGetAppState, sceAppMgrReceiveSystemEvent

### SceGxm (NID 0xf76b66bd, 120)
sceGxmBeginScene, sceGxmColorSurfaceInit, sceGxmColorSurfaceInitDisabled, sceGxmCreateContext, sceGxmCreateRenderTarget, sceGxmDepthStencilSurfaceGetFormat, sceGxmDepthStencilSurfaceInit, sceGxmDepthStencilSurfaceSetBackgroundDepth, sceGxmDepthStencilSurfaceSetForceLoadMode, sceGxmDepthStencilSurfaceSetForceStoreMode, sceGxmDestroyContext, sceGxmDestroyRenderTarget, sceGxmDisplayQueueAddEntry, sceGxmDraw, sceGxmDrawInstanced, sceGxmDrawPrecomputed, sceGxmEndScene, sceGxmFinish, sceGxmGetNotificationRegion, sceGxmGetPrecomputedDrawSize, sceGxmGetPrecomputedFragmentStateSize, sceGxmGetPrecomputedVertexStateSize, sceGxmInitialize, sceGxmMapFragmentUsseMemory, sceGxmMapMemory, sceGxmMapVertexUsseMemory, sceGxmNotificationWait, sceGxmPadHeartbeat, sceGxmPrecomputedDrawInit, sceGxmPrecomputedDrawSetParams, sceGxmPrecomputedDrawSetVertexStream, sceGxmPrecomputedFragmentStateInit, sceGxmPrecomputedFragmentStateSetDefaultUniformBuffer, sceGxmPrecomputedFragmentStateSetTexture, sceGxmPrecomputedVertexStateGetDefaultUniformBuffer, sceGxmPrecomputedVertexStateInit, sceGxmPrecomputedVertexStateSetDefaultUniformBuffer, sceGxmPrecomputedVertexStateSetTexture, sceGxmPrecomputedVertexStateSetUniformBuffer, sceGxmProgramFindParameterByName, sceGxmProgramFindParameterBySemantic, sceGxmProgramGetDefaultUniformBufferSize, sceGxmProgramGetParameter, sceGxmProgramParameterGetArraySize, sceGxmProgramParameterGetCategory, sceGxmProgramParameterGetComponentCount, sceGxmProgramParameterGetContainerIndex, sceGxmProgramParameterGetName, sceGxmProgramParameterGetResourceIndex, sceGxmProgramParameterGetType, sceGxmReserveFragmentDefaultUniformBuffer, sceGxmReserveVertexDefaultUniformBuffer, sceGxmSetBackDepthBias, sceGxmSetBackDepthFunc, sceGxmSetBackDepthWriteEnable, sceGxmSetBackFragmentProgramEnable, sceGxmSetBackPolygonMode, sceGxmSetBackStencilFunc, sceGxmSetBackStencilRef, sceGxmSetCullMode, sceGxmSetFragmentDefaultUniformBuffer, sceGxmSetFragmentProgram, sceGxmSetFragmentTexture, sceGxmSetFrontDepthBias, sceGxmSetFrontDepthFunc, sceGxmSetFrontDepthWriteEnable, sceGxmSetFrontFragmentProgramEnable, sceGxmSetFrontPolygonMode, sceGxmSetFrontStencilFunc, sceGxmSetFrontStencilRef, sceGxmSetPrecomputedFragmentState, sceGxmSetPrecomputedVertexState, sceGxmSetRegionClip, sceGxmSetTwoSidedEnable, sceGxmSetUniformDataF, sceGxmSetVertexProgram, sceGxmSetVertexStream, sceGxmSetVertexTexture, sceGxmSetVertexUniformBuffer, sceGxmSetViewport, sceGxmSetViewportEnable, sceGxmShaderPatcherCreate, sceGxmShaderPatcherCreateFragmentProgram, sceGxmShaderPatcherCreateMaskUpdateFragmentProgram, sceGxmShaderPatcherCreateVertexProgram, sceGxmShaderPatcherDestroy, sceGxmShaderPatcherGetProgramFromId, sceGxmShaderPatcherRegisterProgram, sceGxmShaderPatcherReleaseFragmentProgram, sceGxmShaderPatcherReleaseVertexProgram, sceGxmShaderPatcherUnregisterProgram, sceGxmSyncObjectCreate, sceGxmSyncObjectDestroy, sceGxmTextureGetData, sceGxmTextureGetFormat, sceGxmTextureGetGammaMode, sceGxmTextureGetHeight, sceGxmTextureGetMipmapCount, sceGxmTextureGetStride, sceGxmTextureGetType, sceGxmTextureGetUAddrMode, sceGxmTextureGetWidth, sceGxmTextureInitCube, sceGxmTextureInitLinear, sceGxmTextureInitLinearStrided, sceGxmTextureInitSwizzled, sceGxmTextureInitSwizzledArbitrary, sceGxmTextureSetFormat, sceGxmTextureSetGammaMode, sceGxmTextureSetLodBias, sceGxmTextureSetMagFilter, sceGxmTextureSetMinFilter, sceGxmTextureSetMipFilter, sceGxmTextureSetUAddrMode, sceGxmTextureSetVAddrMode, sceGxmTransferCopy, sceGxmTransferDownscale, sceGxmUnmapFragmentUsseMemory, sceGxmUnmapMemory, sceGxmUnmapVertexUsseMemory

### SceCtrl (NID 0xd197e3c7, 3)
sceCtrlPeekBufferPositive, sceCtrlReadBufferPositive2, sceCtrlSetSamplingMode

### SceNet (NID 0x6bf8b2a2, 24)
sceNetAccept, sceNetBind, sceNetConnect, sceNetEpollControl, sceNetEpollCreate, sceNetEpollDestroy, sceNetEpollWait, sceNetErrnoLoc, sceNetHtons, sceNetInetPton, sceNetInit, sceNetListen, sceNetRecv, sceNetRecvfrom, sceNetResolverCreate, sceNetResolverDestroy, sceNetResolverStartNtoa, sceNetSend, sceNetSendto, sceNetSetsockopt, sceNetShutdown, sceNetSocket, sceNetSocketClose, sceNetTerm

### SceAudio (NID 0x438bb957, 5)
sceAudioOutGetAdopt, sceAudioOutOpenPort, sceAudioOutOutput, sceAudioOutReleasePort, sceAudioOutSetVolume

### SceCommonDialog (NID 0xe537816c, 22)
sceCommonDialogUpdate, sceImeDialogGetResult, sceImeDialogGetStatus, sceImeDialogInit, sceImeDialogTerm, sceNetCheckDialogAbort, sceNetCheckDialogGetResult, sceNetCheckDialogGetStatus, sceNetCheckDialogInit, sceNetCheckDialogTerm, sceNpTrophySetupDialogGetResult, sceNpTrophySetupDialogGetStatus, sceNpTrophySetupDialogInit, sceNpTrophySetupDialogTerm, sceSaveDataDialogContinue, sceSaveDataDialogFinish, sceSaveDataDialogGetResult, sceSaveDataDialogGetStatus, sceSaveDataDialogGetSubStatus, sceSaveDataDialogInit, sceSaveDataDialogSubClose, sceSaveDataDialogTerm

### SceAvPlayer (NID 0xfa10ce65, 13)
sceAvPlayerAddSource, sceAvPlayerClose, sceAvPlayerEnableStream, sceAvPlayerGetAudioData, sceAvPlayerGetStreamInfo, sceAvPlayerGetVideoData, sceAvPlayerInit, sceAvPlayerIsActive, sceAvPlayerPause, sceAvPlayerResume, sceAvPlayerStart, sceAvPlayerStop, sceAvPlayerStreamCount

### SceIme (NID 0xd2553017, 3)
sceImeClose, sceImeOpen, sceImeUpdate

### SceNpTrophy (NID 0x4332c10d, 7)
sceNpTrophyCreateContext, sceNpTrophyCreateHandle, sceNpTrophyDestroyContext, sceNpTrophyDestroyHandle, sceNpTrophyInit, sceNpTrophyTerm, sceNpTrophyUnlockTrophy

### SceNpManager (NID 0xd8835093, 1)
sceNpInit

### SceScreenShot (NID 0xf26fc97d, 3)
sceScreenShotDisable, sceScreenShotEnable, sceScreenShotSetOverlayImage

### ScePower (NID 0x1082da7f, 1)
scePowerSetConfigurationMode

### SceFiber (NID 0xf88daa70, 6)
_sceFiberInitializeImpl, sceFiberFinalize, sceFiberGetSelf, sceFiberReturnToThread, sceFiberRun, sceFiberSwitch

### SceDisplayUser (NID 0x4faacd11, 1)
sceDisplaySetFrameBuf

### SceDisplay (NID 0x5ed8f994, 5)
sceDisplayGetRefreshRate, sceDisplayRegisterVblankStartCallback, sceDisplayUnregisterVblankStartCallback, sceDisplayWaitVblankStart, sceDisplayWaitVblankStartCB

### SceTouch (NID 0x3e4f4a81, 3)
sceTouchGetPanelInfo, sceTouchPeek, sceTouchSetSamplingState

### SceSystemGesture (NID 0xaf3fe2d3, 7)
sceSystemGestureCreateTouchRecognizer, sceSystemGestureFinalizePrimitiveTouchRecognizer, sceSystemGestureGetTouchEventByIndex, sceSystemGestureGetTouchEventsCount, sceSystemGestureInitializePrimitiveTouchRecognizer, sceSystemGestureUpdatePrimitiveTouchRecognizer, sceSystemGestureUpdateTouchRecognizer

### SceNetCtl (NID 0xc6083ae1, 7)
sceNetCtlAdhocDisconnect, sceNetCtlAdhocGetInAddr, sceNetCtlAdhocGetPeerList, sceNetCtlAdhocRegisterCallback, sceNetCtlAdhocUnregisterCallback, sceNetCtlInit, sceNetCtlTerm

### SceNgs (NID 0xb01598d9, 34)
sceNgsPatchCreateRouting, sceNgsPatchGetInfo, sceNgsPatchRemoveRouting, sceNgsRackGetRequiredMemorySize, sceNgsRackGetVoiceHandle, sceNgsRackInit, sceNgsRackRelease, sceNgsSystemGetRequiredMemorySize, sceNgsSystemInit, sceNgsSystemRelease, sceNgsSystemUpdate, sceNgsVoiceBypassModule, sceNgsVoiceDefGetAtrac9Voice, sceNgsVoiceDefGetCompressorBuss, sceNgsVoiceDefGetDelayBuss, sceNgsVoiceDefGetDistortionBuss, sceNgsVoiceDefGetEqBuss, sceNgsVoiceDefGetMasterBuss, sceNgsVoiceDefGetMixerBuss, sceNgsVoiceDefGetPitchShiftBuss, sceNgsVoiceDefGetReverbBuss, sceNgsVoiceDefGetTemplate1, sceNgsVoiceGetInfo, sceNgsVoiceGetParamsOutOfRange, sceNgsVoiceGetStateData, sceNgsVoiceKeyOff, sceNgsVoiceKill, sceNgsVoiceLockParams, sceNgsVoicePatchSetVolumesMatrix, sceNgsVoicePause, sceNgsVoicePlay, sceNgsVoiceResume, sceNgsVoiceSetModuleCallback, sceNgsVoiceUnlockParams

### SceJpegUser (NID 0x880bf710, 6)
sceJpegCsc, sceJpegDecodeMJpegYCbCr, sceJpegFinishMJpeg, sceJpegGetOutputInfo, sceJpegInitMJpegWithParam, sceJpegMJpegCsc

### SceLibc (NID 0xbe43bb07, 88)
_Ctype(var), _Mbtowc, _Stderr(var), _Stdin(var), _Stdout(var), _Stod, _Stodx, _Stofx, _Stoldx, _Stollx, _Stolx, _Stoul, _Stoull, _Stoullx, _Stoulx, _Tolotab(var), _Touptab(var), _Wctomb, __aeabi_atexit, __cxa_atexit, __cxa_guard_acquire, __cxa_guard_release, __cxa_set_dso_handle_main, __tls_get_addr, _sceLdTlsRegisterModuleInfo, _sceLibcErrnoLoc, abort, abs, exit, fclose, feof, ferror, fflush, fopen, fprintf, fputs, fread, freopen, getc, gmtime, localtime, longjmp, memchr, memcmp, memcpy, memmove, memset, qsort, rand, setjmp, snprintf, sprintf, srand, sscanf, strcasecmp, strcat, strchr, strcmp, strcoll, strcpy, strcpy_s, strcspn, strerror, strftime, strlen, strncat, strncmp, strncpy, strpbrk, strrchr, strstr, strtok, strtol, swprintf, time, ungetc, vsnprintf, wcscmp, wcscpy, wcscpy_s, wcslen, wcsncmp, wcsncpy, wcsstr, wmemcmp, wmemcpy, wmemmove, wmemset

### SceLibm (NID 0xcdae3c7d, 37)
_Cosh, _FDtest, _FLog, _FSinx, _Log, _Sinh, _Sinx, acos, acosf, asin, asinf, atan, atan2, atan2f, atanf, ceil, exp, expf, fabsf, floor, floorf, fmod, fmodf, frexp, ldexp, ldexpf, ldexpl, modf, modff, pow, powf, roundf, sqrt, sqrtf, tan, tanf, tanh

### SceLibstdcxx (NID 0xf7629240, 33)
_Atomic_compare_exchange_weak_4, _Atomic_fetch_add_4, _Atomic_fetch_sub_4, _Atomic_load_4, _Thrd_current, _Thrd_equal, _Thrd_lt, _Xtime_get_ticks, _ZNKSt9exception8_DoraiseEv, _ZNKSt9type_infoeqERKS_, _ZNSt13_Regex_traitsIcE6_NamesE(var), _ZNSt13_Regex_traitsIwE6_NamesE(var), _ZNSt6_Mutex5_LockEv, _ZNSt6_Mutex7_UnlockEv, _ZNSt6_MutexC1Ev, _ZNSt6_MutexD1Ev, _ZNSt6_WinitC1Ev, _ZNSt6_WinitD1Ev, _ZNSt8ios_base4InitC1Ev, _ZNSt8ios_base4InitD1Ev, _ZNSt8ios_base5_InitEv, _ZNSt8ios_base5clearENSt5_IosbIiE8_IostateEb, _ZNSt8ios_baseD2Ev, _ZNSt9exceptionD2Ev, _ZSt11_Xbad_allocv, _ZSt13_Syserror_mapi, _ZSt13_Xregex_errorNSt15regex_constants10error_typeE, _ZSt14_Xlength_errorPKc, _ZSt14_Xout_of_rangePKc, _ZSt4_Fpz(var), _ZSt7_BADOFF(var), _ZSt7nothrow(var), _ZnwjRKSt9nothrow_t

### SceLibKernel (NID 0xcae9ace6, 39)
__sce_aeabi_idiv0, __sce_aeabi_ldiv0, __stack_chk_fail, __stack_chk_guard(var), sceClibMemset, sceClibPrintf, sceIoDopen, sceIoDread, sceIoGetstat, sceIoLseek, sceIoMkdir, sceIoOpen, sceIoPread, sceIoRemove, sceIoRename, sceIoSync, sceKernelCancelEventFlag, sceKernelCreateEventFlag, sceKernelCreateLwMutex, sceKernelCreateSema, sceKernelCreateThread, sceKernelDeleteLwMutex, sceKernelGetProcessTimeWide, sceKernelGetSemaInfo, sceKernelGetThreadCurrentPriority, sceKernelGetThreadExitStatus, sceKernelGetThreadId, sceKernelGetThreadInfo, sceKernelLoadStartModule, sceKernelLockLwMutex, sceKernelLockLwMutexCB, sceKernelPollEventFlag, sceKernelStartThread, sceKernelTryLockLwMutex, sceKernelUnlockLwMutex, sceKernelWaitEventFlag, sceKernelWaitEventFlagCB, sceKernelWaitSema, sceKernelWaitThreadEnd

### SceIofilemgr (NID 0xf2ff276e, 4)
sceIoClose, sceIoDclose, sceIoRead, sceIoWrite

### SceProcessmgr (NID 0x2dd91812, 1)
sceKernelPowerTick

### SceSysmem (NID 0x37fe725a, 5)
sceKernelAllocMemBlock, sceKernelFindMemBlockByAddr, sceKernelFreeMemBlock, sceKernelGetFreeMemorySize, sceKernelGetMemBlockBase

### SceThreadmgr (NID 0x859a24b1, 14)
ksceKernelDelayThread, ksceKernelDelayThreadCB, ksceKernelExitDeleteThread, sceKernelChangeThreadCpuAffinityMask, sceKernelChangeThreadPriority, sceKernelClearEventFlag, sceKernelCreateCallback, sceKernelDeleteCallback, sceKernelDeleteEventFlag, sceKernelDeleteSema, sceKernelDeleteThread, sceKernelPollSema, sceKernelSetEventFlag, sceKernelSignalSema

### SceThreadmgrCoredumpTime (NID 0x5e8d0e22, 1)
ksceKernelExitThread

### SceDebugLed (NID 0xae004c0a, 1)
ksceKernelSetGPO