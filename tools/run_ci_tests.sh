#!/usr/bin/env bash
# Automated CI & local regression suite:
#   - All GPU unit tests (using Mesa Lavapipe on headless CI runners)
#   - upscaler-support-test under BB_VRAM_LIMIT_MB=1962
#   - Standalone C runtime tests (pad-test, file-mods-test, content-test, audio-hrtf-test)
#   - Binary guards: PT_TLS <= 0x124e8 and 0 AVX-512 (%zmm) instructions
#   - GameEngine PS4_SYSV_ABI & frame-rate overlap verification
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$ROOT"

NINJA_BIN="${NINJA:-$(command -v ninja || echo /mnt/SSD2/Bloodborne_Vulkan_Project/AI_WORK_FOR_PORTING/toolchain/bin/ninja)}"
CC_BIN="${CC:-$(command -v gcc-14 || command -v gcc)}"
BUILD_GPU="${BUILD_GPU:-$ROOT/build_gpu}"
LIBBBGPU="${LIBBBGPU:-$ROOT/out/gpu/libbbgpu.so}"
if [[ ! -f "$LIBBBGPU" && -f "$BUILD_GPU/libbbgpu.so" ]]; then
    LIBBBGPU="$BUILD_GPU/libbbgpu.so"
fi

# On headless CI runners with Mesa Lavapipe installed, point the Vulkan loader at Lavapipe
# unless the caller already selected a Vulkan ICD.
if [[ "${CI:-}" == "true" && -z "${VK_DRIVER_FILES:-}" && -z "${VK_ICD_FILENAMES:-}" ]]; then
    for icd in \
        /usr/share/vulkan/icd.d/lvp_icd.x86_64.json \
        /usr/share/vulkan/icd.d/lvp_icd.json; do
        if [[ -f "$icd" ]]; then
            export VK_DRIVER_FILES="$icd"
            export VK_ICD_FILENAMES="$icd"
            echo "[ci-tests] Using Mesa Lavapipe ICD: $icd"
            break
        fi
    done
fi

GPU_TESTS=(
    motion-history-test
    motion-shader-test
    ui-composition-test
    cp-decoder-test
    fx-init-clear-test
    effect-flags-test
    settings-test
    menu-i18n-test
    scene-resolution-test
    taa-shader-test
    camera-motion-test
    translation-memory-test
    upscaler-support-test
    srt-walker-fault-test
    crash-blackbox-test
    item-spawner-test
    gparam-lerp-fix-test
    remo-seam-test
    yebis-bloom-math-test
    native-stream-batch-dirty-test
    ui-resources-test
    shader-ids-test
    native-shaders-amd-test
    present-pacing-test
    ui-interp-test
    static-mesh-registry-test
    bindless-registry-test
    gbuf-mdi-test
    clustered-lights-test
    volumetric-fog-test
    rt-accel-test
    rt-shadows-test
    rt-reflections-test
    rt-gi-test
    gpu-skinning-test
    pipeline-store-integrity-test
)

echo "[ci-tests] Building ${#GPU_TESTS[@]} GPU unit tests..."
"$NINJA_BIN" -C "$BUILD_GPU" "${GPU_TESTS[@]}"

export LD_LIBRARY_PATH="$BUILD_GPU:$ROOT/out/gpu:${LD_LIBRARY_PATH:-}"
for t in "${GPU_TESTS[@]}"; do
    echo "[ci-tests] Running $t..."
    "$BUILD_GPU/$t"
done

echo "[ci-tests] Running upscaler-support-test with BB_VRAM_LIMIT_MB=1962..."
BB_VRAM_LIMIT_MB=1962 "$BUILD_GPU/upscaler-support-test"

echo "[ci-tests] Building and running C runtime tests (pad, file-mods, content, audio-hrtf)..."
mkdir -p "$ROOT/out"
read -r -a includes <<< "$(pkg-config --cflags vulkan sdl3)"
read -r -a libraries <<< "$(pkg-config --libs vulkan sdl3)"
extra_inc=()
if [[ -d /opt/bb-deps/include ]]; then
    extra_inc=(-I/opt/bb-deps/include)
fi

"$CC_BIN" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread "${extra_inc[@]}" "${includes[@]}" \
    -I. -Isrc tests/test_pad.c "${libraries[@]}" -lm -o "$ROOT/out/pad-test"
"$ROOT/out/pad-test"

"$CC_BIN" -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -I. -Isrc \
    tests/test_file_mods.c -o "$ROOT/out/file-mods-test"
"$ROOT/out/file-mods-test"

"$CC_BIN" -std=c11 -D_GNU_SOURCE -O2 -g -Wall -Wextra -Werror -I. -Isrc \
    tests/test_content.c src/runtime_content.c -o "$ROOT/out/content-test"
"$ROOT/out/content-test"

"$CC_BIN" -std=c11 -O2 -g -Wall -Wextra -Werror -I. -Isrc \
    tests/test_audio_hrtf.c src/runtime_audio_hrtf.c -lm -o "$ROOT/out/audio-hrtf-test"
"$ROOT/out/audio-hrtf-test"

echo "[ci-tests] Checking binary guards on $LIBBBGPU..."
if [[ ! -f "$LIBBBGPU" ]]; then
    echo "ERROR: $LIBBBGPU not found!" >&2
    exit 1
fi

tls_hex="$(readelf -lW "$LIBBBGPU" | awk '$1=="TLS" {print $6; exit}')"
if [[ -z "$tls_hex" ]]; then
    echo "ERROR: could not parse PT_TLS from $LIBBBGPU" >&2
    exit 1
fi
tls_dec=$((tls_hex))
tls_limit=$((0x124e8))
tls_headroom=$((tls_limit - tls_dec))
printf "[ci-tests] libbbgpu.so PT_TLS = 0x%x (%d B) / limit 0x%x (%d B), headroom = %d B\n" \
    "$tls_dec" "$tls_dec" "$tls_limit" "$tls_limit" "$tls_headroom"
if (( tls_dec > tls_limit )); then
    printf "ERROR: PT_TLS 0x%x exceeds 0x%x limit!\n" "$tls_dec" "$tls_limit" >&2
    exit 1
fi

zmm_count="$(objdump -d "$LIBBBGPU" | grep -c '%zmm' || true)"
echo "[ci-tests] libbbgpu.so AVX-512 (%zmm) count = $zmm_count"
if (( zmm_count != 0 )); then
    echo "ERROR: found $zmm_count forbidden AVX-512 (%zmm) instructions in $LIBBBGPU!" >&2
    exit 1
fi

if [[ -f "$ROOT/out/bb-vulkan" ]]; then
    bb_zmm="$(objdump -d "$ROOT/out/bb-vulkan" | grep -c '%zmm' || true)"
    echo "[ci-tests] out/bb-vulkan AVX-512 (%zmm) count = $bb_zmm"
    if (( bb_zmm != 0 )); then
        echo "ERROR: found $bb_zmm forbidden AVX-512 (%zmm) instructions in out/bb-vulkan!" >&2
        exit 1
    fi
fi

echo "[ci-tests] Running verify_game_engine_asm.py..."
python3 "$ROOT/tools/verify_game_engine_asm.py"

echo "[ci-tests] Running soak_live_switch.py --dry-run..."
python3 "$ROOT/tools/soak_live_switch.py" --dry-run

echo "[ci-tests] ALL UNIT TESTS & BINARY GUARDS PASSED!"
