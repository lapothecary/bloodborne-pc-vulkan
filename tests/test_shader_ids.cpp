// SPDX-License-Identifier: GPL-2.0-or-later
// Verify the central Shader::Ids catalog against uniqueness invariants and
// dantelion_gx/shaders/shaders_manifest.json (Step 8a).
#include <cassert>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include "shader/bb_shader_ids.h"

namespace {

std::string LoadManifestText() {
    namespace fs = std::filesystem;
    const std::array<fs::path, 4> candidates{
        "dantelion_gx/shaders/shaders_manifest.json",
        "../dantelion_gx/shaders/shaders_manifest.json",
        "../../dantelion_gx/shaders/shaders_manifest.json",
        fs::path(__FILE__).parent_path().parent_path() / "dantelion_gx/shaders/shaders_manifest.json",
    };
    for (const auto& p : candidates) {
        std::ifstream f(p);
        if (f) {
            std::ostringstream ss;
            ss << f.rdbuf();
            return ss.str();
        }
    }
    return {};
}

std::string EscapeJsonString(const char* raw) {
    std::string out;
    for (const char* p = raw; *p; ++p) {
        if (*p == '\\') {
            out += "\\\\";
        } else if (*p == '"') {
            out += "\\\"";
        } else {
            out += *p;
        }
    }
    return out;
}

} // namespace

int main() {
    using namespace Shader::Ids;

    const auto all = AllKnownShaders();
    assert(!all.empty());

    // 1. Non-zero hashes, non-empty metadata, and zero duplicate hashes.
    for (size_t i = 0; i < all.size(); ++i) {
        assert(all[i].hash != 0ull);
        assert(all[i].ppo_name != nullptr && all[i].ppo_name[0] != '\0');
        assert(all[i].role != nullptr && all[i].role[0] != '\0');
        for (size_t j = i + 1; j < all.size(); ++j) {
            if (all[i].hash == all[j].hash) {
                std::fprintf(stderr, "Duplicate ShaderId hash 0x%08llx: %s vs %s\n",
                             static_cast<unsigned long long>(all[i].hash), all[i].ppo_name,
                             all[j].ppo_name);
                return 1;
            }
        }
    }

    // 2. Predicate helper sanity checks.
    assert(IsInstancedGbufVs(kVsInstancedGbufA.hash));
    assert(IsInstancedGbufVs(kVsInstancedGbufB.hash));
    assert(!IsInstancedGbufVs(kVsGxSimple.hash));
    assert(IsAlphaTestGbufPs(kPsAlphaTestGbuf0.hash));
    assert(IsAlphaTestGbufPs(kPsAlphaTestGbuf6.hash));
    assert(!IsAlphaTestGbufPs(kPsDisplayGammaLut1d.hash));
    assert(IsGlowFilterPs(kPsEmissiveToGlow.hash));
    assert(IsGuestAaPs(kPsFxaa3Hq.hash));
    assert(IsPostTonemapCopyPs(kPsLightCmbAlbedo.hash));
    assert(IsPostTonemapFilterPs(kPsRadiationColorParaffin.hash));
    assert(IsPostTonemapFilterPs(kPsLineColorParaffinOverlay.hash));
    assert(!IsPostTonemapFilterPs(kPsDisplayGammaLut1d.hash));

    // 3. Cross-check every `in_manifest == true` entry against shaders_manifest.json.
    const std::string manifest = LoadManifestText();
    assert(!manifest.empty());
    std::size_t manifest_checked = 0;
    for (const auto& entry : all) {
        if (!entry.in_manifest) {
            continue;
        }
        char hash_pat[48];
        std::snprintf(hash_pat, sizeof(hash_pat), "\"hash\": \"0x%016llx\"",
                      static_cast<unsigned long long>(entry.hash));
        const std::size_t pos = manifest.find(hash_pat);
        if (pos == std::string::npos) {
            std::fprintf(stderr, "ShaderId 0x%08llx (%s) missing from shaders_manifest.json\n",
                         static_cast<unsigned long long>(entry.hash), entry.ppo_name);
            return 1;
        }
        // Verify the official .ppo/.vpo name appears in the same shader object before `hash`.
        const std::size_t win_start = pos > 256 ? pos - 256 : 0;
        const std::string window = manifest.substr(win_start, pos - win_start);
        const std::string name_pat = "\"name\": \"" + EscapeJsonString(entry.ppo_name) + "\"";
        if (window.find(name_pat) == std::string::npos) {
            std::fprintf(stderr,
                         "ShaderId 0x%08llx name mismatch in manifest (expected %s)\n",
                         static_cast<unsigned long long>(entry.hash), entry.ppo_name);
            return 1;
        }
        ++manifest_checked;
    }
    assert(manifest_checked >= 15);
    std::printf("PASS: shader-ids-test (%zu named ShaderIds, %zu verified against shaders_manifest.json)\n",
                all.size(), manifest_checked);
    return 0;
}
