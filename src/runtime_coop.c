// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
/* Dynamic bridge between the host C runtime (src/ + gpu/shim/) and the optional
 * Yharnam Together Seamless Co-op module (libbbcoop.so / bbcoop.dll).
 * When co-op is inactive (Offline, Offline Chalice Glyphs, The Hunter's Dream),
 * coop_api stays NULL so every bbcoop_* inline call in bbcoop_api.h is a single
 * predicted-not-taken null check with zero hooks and zero memory overhead. */
#include "runtime.h"
#include "gpu/bbgpu.h"
#include "gpu/bbcoop_api.h"
#include <inttypes.h>
#include <stdio.h>
#include <sys/mman.h>

static const BbCoopApi *coop_api;

typedef struct {
    uint64_t address;
    uint64_t size;
    unsigned flags;
} CoopSegment;

static CoopSegment coop_segments[64];
static size_t coop_segment_count;

const BbCoopApi *runtime_coop_api(void) {
    return __atomic_load_n(&coop_api, __ATOMIC_ACQUIRE);
}

void runtime_coop_register(const BbCoopApi *api) {
    if (!api) {
        __atomic_store_n(&coop_api, NULL, __ATOMIC_RELEASE);
        bbgpu_set_coop_api(NULL);
        return;
    }
    if (api->abi != BBCOOP_ABI_VERSION || api->size != sizeof(BbCoopApi)) {
        return;
    }
    __atomic_store_n(&coop_api, api, __ATOMIC_RELEASE);
    bbgpu_set_coop_api(api);
}

void runtime_coop_note_segment(uint64_t address, uint64_t size, unsigned flags) {
    if (coop_segment_count < sizeof(coop_segments) / sizeof(coop_segments[0])) {
        coop_segments[coop_segment_count++] = (CoopSegment){address, size, flags};
    }
    const BbCoopApi *api = runtime_coop_api();
    if (api && api->note_segment) {
        api->note_segment(address, size, flags);
    }
}

void runtime_coop_install(unsigned char *image, uint64_t eboot_size, const char *app0) {
    const BbCoopApi *api = runtime_coop_api();
    if (!api || !api->install) {
        return;
    }
    if (api->note_segment) {
        for (size_t i = 0; i < coop_segment_count; ++i) {
            api->note_segment(coop_segments[i].address, coop_segments[i].size,
                              coop_segments[i].flags);
        }
    }
    /* 1 MiB executable trampoline block within rel32 reach of the guest image. */
    enum { COOP_CODE_BYTES = 1024 * 1024 };
    void *coop_code = runtime_low_map(COOP_CODE_BYTES, PROT_READ | PROT_WRITE | PROT_EXEC);
    if (!coop_code) {
        printf("Co-op: failed to map 1 MiB trampoline block near guest image\n");
    }
    api->install(image, eboot_size, coop_code, coop_code ? COOP_CODE_BYTES : 0, app0);
    printf("Co-op: Yharnam Together hooks installed (eboot=%#" PRIx64 " bytes)\n", eboot_size);
}
