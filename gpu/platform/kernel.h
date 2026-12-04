// SPDX-License-Identifier: GPL-2.0-or-later
// bbport: libkernel functions the GPU library implements (shim/bbgpu.cpp: clocks and process
// facts from the port's runtime) or needs. The online module links against these names.
#pragma once

#include "common/types.h"

namespace Libraries::Kernel {

#ifndef BB_HOST_EXPORT
#define BB_HOST_EXPORT
#endif

u64 PS4_SYSV_ABI sceKernelGetTscFrequency();
u64 PS4_SYSV_ABI sceKernelReadTsc();
BB_HOST_EXPORT u64 PS4_SYSV_ABI sceKernelGetProcessTime();
BB_HOST_EXPORT u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounter();
BB_HOST_EXPORT u64 PS4_SYSV_ABI sceKernelGetProcessTimeCounterFrequency();
/// 0: the port is a base PS4, never a PS4 Pro.
s32 PS4_SYSV_ABI sceKernelIsNeoMode();
BB_HOST_EXPORT s32 PS4_SYSV_ABI sceKernelGetCompiledSdkVersion(s32* ver);
BB_HOST_EXPORT s32 PS4_SYSV_ABI sceKernelUsleep(u32 microseconds);
/// The calling guest thread's errno.
BB_HOST_EXPORT int* PS4_SYSV_ABI __Error();

} // namespace Libraries::Kernel
