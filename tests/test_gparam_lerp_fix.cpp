// SPDX-License-Identifier: GPL-2.0-or-later
#include "bbport_gparam_lerp_fix.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>

namespace {

template <typename T>
struct MockHandler {
    alignas(8) std::uint8_t header[0x38]{};
    alignas(8) std::uint8_t node0[0x30]{};
    alignas(8) std::uint8_t node1[0x30]{};

    MockHandler(std::uint32_t id0, T val0, std::uint32_t id1, T val1) {
        constexpr std::size_t val_off = (sizeof(T) == 8) ? 0x20 : 0x1c;
        const std::uint8_t* p0 = node0;
        const std::uint8_t* p1 = node1;
        const std::uint8_t* null_ptr = nullptr;
        std::memcpy(header + 0x30, &p0, sizeof(p0));
        std::memcpy(node0 + 0x10, &p1, sizeof(p1));
        std::memcpy(node0 + 0x18, &id0, sizeof(id0));
        std::memcpy(node0 + val_off, &val0, sizeof(val0));
        std::memcpy(node1 + 0x10, &null_ptr, sizeof(null_ptr));
        std::memcpy(node1 + 0x18, &id1, sizeof(id1));
        std::memcpy(node1 + val_off, &val1, sizeof(val1));
    }
};

void TestResearchHallInt32Bug() {
    // Research Hall m35_00_00_00: LutSourceId = 3 and NumBaseSamples = 3 interpolated 3 -> 3 over 0.5 s.
    // At 60 FPS (k=1/30, 3/30) and 120 FPS (k=2/60, 6/60), original float32 math yields 2.99999976f -> 2.
    MockHandler<std::int32_t> h(100u, 3, 200u, 7);

    for (int denom : {15, 30, 60, 90, 120, 144, 170, 240}) {
        for (int k = 0; k <= denom; ++k) {
            const float t = static_cast<float>(k) / static_cast<float>(denom);
            const std::int32_t bkp = 3;
            std::int32_t out = -999;
            assert(BbGParamLerpFix::BlendI32(&h, 100u, &bkp, &out, t));
            assert(out == 3);

            const std::int32_t bkp7 = 7;
            std::int32_t out7 = -999;
            assert(BbGParamLerpFix::BlendI32(&h, 200u, &bkp7, &out7, t));
            assert(out7 == 7);
        }
    }

    // Missing ID must return false and leave dst untouched.
    std::int32_t bkp = 3;
    std::int32_t untouched = 12345;
    assert(!BbGParamLerpFix::BlendI32(&h, 999u, &bkp, &untouched, 0.5f));
    assert(untouched == 12345);
}

void TestPs4TruncationParityWhenDifferent() {
    // Critical PS4 parity case: ColorGrading::Enable blends 0 -> 1 while LutSourceId blends -1 -> 3.
    // Must keep PS4 truncation toward zero (Enable stays 0 until t >= 1.0f).
    MockHandler<std::int32_t> h(0u, 1, 1u, 3);
    const std::int32_t zero = 0;
    std::int32_t out = -1;
    assert(BbGParamLerpFix::BlendI32(&h, 0u, &zero, &out, 0.5f));
    assert(out == 0);
    assert(BbGParamLerpFix::BlendI32(&h, 0u, &zero, &out, 0.999f));
    assert(out == 0);
    assert(BbGParamLerpFix::BlendI32(&h, 0u, &zero, &out, 1.0f));
    assert(out == 1);

    // -1 -> 3 at t = 0.0, 0.5, 1.0
    const std::int32_t neg1 = -1;
    assert(BbGParamLerpFix::BlendI32(&h, 1u, &neg1, &out, 0.0f));
    assert(out == -1);
    assert(BbGParamLerpFix::BlendI32(&h, 1u, &neg1, &out, 0.5f));
    assert(out == 1);
    assert(BbGParamLerpFix::BlendI32(&h, 1u, &neg1, &out, 1.0f));
    assert(out == 3);

    // NaN / negative t safely returns backup
    assert(BbGParamLerpFix::BlendI32(&h, 1u, &neg1, &out, -0.5f));
    assert(out == -1);
    assert(BbGParamLerpFix::BlendI32(&h, 1u, &neg1, &out, std::numeric_limits<float>::quiet_NaN()));
    assert(out == -1);
}

void TestAllIntegerTypesIdentityAndBounds() {
    const float bad_ts[] = {1.0f / 30.0f, 3.0f / 30.0f, 1.0f / 10.0f, 1.0f / 6.0f, 0.5f, 29.0f / 30.0f};
    const int identity_vals[] = {-5, -3, 0, 1, 3, 5, 6, 7, 9, 10, 11, 12, 13, 14, 15, 18, 19, 127};

    for (float t : bad_ts) {
        for (int v : identity_vals) {
            if (v >= 0) {
                assert(BbGParamLerpFix::LerpScalarInt<std::uint8_t>(static_cast<std::uint8_t>(v),
                                                                    static_cast<std::uint8_t>(v), t) == v);
                assert(BbGParamLerpFix::LerpScalarInt<std::uint16_t>(static_cast<std::uint16_t>(v),
                                                                     static_cast<std::uint16_t>(v), t) == v);
                assert(BbGParamLerpFix::LerpScalarInt<std::uint32_t>(static_cast<std::uint32_t>(v),
                                                                     static_cast<std::uint32_t>(v), t) ==
                       static_cast<std::uint32_t>(v));
                assert(BbGParamLerpFix::LerpScalarInt<std::uint64_t>(static_cast<std::uint64_t>(v),
                                                                     static_cast<std::uint64_t>(v), t) ==
                       static_cast<std::uint64_t>(v));
            }
            assert(BbGParamLerpFix::LerpScalarInt<std::int8_t>(static_cast<std::int8_t>(v),
                                                               static_cast<std::int8_t>(v), t) == v);
            assert(BbGParamLerpFix::LerpScalarInt<std::int16_t>(static_cast<std::int16_t>(v),
                                                                static_cast<std::int16_t>(v), t) == v);
            assert(BbGParamLerpFix::LerpScalarInt<std::int32_t>(v, v, t) == v);
            assert(BbGParamLerpFix::LerpScalarInt<std::int64_t>(v, v, t) == v);
        }
    }

    // Extreme limits (must be UB-free and strictly clamped).
    assert(BbGParamLerpFix::LerpScalarInt<std::uint32_t>(0u, 0xffffffffu, 0.9999999f) <= 0xffffffffu);
    assert(BbGParamLerpFix::LerpScalarInt<std::uint32_t>(0xffffffffu, 0xffffffffu, 1.0f / 30.0f) == 0xffffffffu);
    assert(BbGParamLerpFix::LerpScalarInt<std::uint64_t>(0ull, std::numeric_limits<std::uint64_t>::max(), 0.5f) > 0ull);
    assert(BbGParamLerpFix::LerpScalarInt<std::int64_t>(std::numeric_limits<std::int64_t>::min(),
                                                        std::numeric_limits<std::int64_t>::max(), 0.5f) >=
           std::numeric_limits<std::int64_t>::min());

    // Verify 64-bit node value offset (+0x20) via BlendU64 and BlendI64.
    MockHandler<std::uint64_t> hu64(7u, 13ull, 8u, 99ull);
    std::uint64_t u64_bkp = 13ull, u64_out = 0ull;
    assert(BbGParamLerpFix::BlendU64(&hu64, 7u, &u64_bkp, &u64_out, 1.0f / 30.0f));
    assert(u64_out == 13ull);

    MockHandler<std::int64_t> hi64(7u, -3ll, 8u, 10ll);
    std::int64_t i64_bkp = -3ll, i64_out = 0ll;
    assert(BbGParamLerpFix::BlendI64(&hi64, 7u, &i64_bkp, &i64_out, 1.0f / 30.0f));
    assert(i64_out == -3ll);
}

void TestByte4PerChannelIdentity() {
    // Channels 0 (R=3), 2 (B=255), 3 (A=14) stay identical while channel 1 (G) blends 10 -> 200.
    // Unchanged channels must never dip downward due to float32 truncation.
    const std::uint32_t bkp = 0x0eff0a03u;
    const std::uint32_t tgt = 0x0effc803u;
    MockHandler<std::uint32_t> hb4(42u, tgt, 43u, 0x03030303u);

    for (float t : {1.0f / 30.0f, 3.0f / 30.0f, 0.1f, 0.5f, 0.9f}) {
        std::uint32_t out = 0u;
        assert(BbGParamLerpFix::BlendByte4(&hb4, 42u, &bkp, &out, t));
        assert((out & 0x000000ffu) == 0x03u);
        assert(((out >> 16) & 0xffu) == 0xffu);
        assert(((out >> 24) & 0xffu) == 0x0eu);
        const std::uint8_t g = static_cast<std::uint8_t>((out >> 8) & 0xffu);
        assert(g >= 10u && g <= 200u);
    }

    // All-identical byte4 (0x03030303 -> 0x03030303)
    const std::uint32_t all3 = 0x03030303u;
    std::uint32_t out3 = 0u;
    assert(BbGParamLerpFix::BlendByte4(&hb4, 43u, &all3, &out3, 1.0f / 30.0f));
    assert(out3 == all3);
}

} // namespace

int main() {
    TestResearchHallInt32Bug();
    TestPs4TruncationParityWhenDifferent();
    TestAllIntegerTypesIdentityAndBounds();
    TestByte4PerChannelIdentity();
    assert(BbGParamLerpFix::HookTable().size() == 9);
    std::puts("gparam-lerp-fix-test: all checks passed");
    return 0;
}
