// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

// Made by switch32/pvr/gen_pvr.py: do not edit. Function names and NIDs from
// PVR_PSP2 (GrapheneCt, https://github.com/GrapheneCt/PVR_PSP2).
// What a game should not need: the driver's internals (libgpu_es4_ext, KEGL)
// and GL functions Mesa does not have. Logged when called.

#include <module/module.h>

EXPORT(int, KEGLAllocDeviceMemPsp2) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLAllocDeviceMemTrack) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLAwakeRenderSurface) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLBindImage) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLCreateRenderSurface) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLDestroyRenderSurface) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLFreeDeviceMemPsp2) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLFreeDeviceMemTrack) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLGetDrawableParameters) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLGetImageSource) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLHibernateRenderSurface) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLResizeRenderSurface) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLSurfaceBind) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLSurfaceUnbind) {
    return UNIMPLEMENTED();
}

EXPORT(int, KEGLUnbindImage) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSEventObjectClose) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSEventObjectOpen) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSEventObjectWait) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSFlushCPUCacheRange) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSIsProcessPrivileged) {
    return UNIMPLEMENTED();
}

EXPORT(int, OSTermClient) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVAllocUserModeMem) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVCallocUserModeMem) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVClockus) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVCloseDCDevice) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVCreateAppHintState) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVCreateDCSwapChain) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVCreateMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVDebugAssertFail) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVDebugPrintf) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVDestroyDCSwapChain) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVDestroyMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVEnumDCDims) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVEnumDCFormats) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVEnumerateDeviceClass) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVFreeAppHintState) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVFreeUserModeMem) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetAppHint) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetCurrentProcessID) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetDCBuffers) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetDCInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetDeviceMemHeapInfo) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetErrorString) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVGetLibFuncAddr) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVLoadLibrary) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVLockMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVMapDeviceClassMemory) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVMemCopy) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVMemSet) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVOpenDCDevice) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVReallocUserModeMem) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVReleaseThreadQuanta) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVSetLocale) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVSwapToDCBuffer) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVSwapToDCSystem) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVUnloadLibrary) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVUnlockMutex) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVUnmapDeviceClassMemory) {
    return UNIMPLEMENTED();
}

EXPORT(int, PVRSRVWaitus) {
    return UNIMPLEMENTED();
}

EXPORT(int, SGX2DQueryBlitsComplete) {
    return UNIMPLEMENTED();
}

EXPORT(int, SGXQueue2DTransfer) {
    return UNIMPLEMENTED();
}

EXPORT(int, SGXQueueTransfer) {
    return UNIMPLEMENTED();
}

