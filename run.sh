#!/usr/bin/env bash
set -euo pipefail
_BB_SCRIPT_DIR="$(cd -- "$(dirname -- "$0")" && pwd)"
_BB_RUN_SH_REL="run.sh"
if [[ "$(basename -- "$_BB_SCRIPT_DIR")" == "scripts" && -f "$_BB_SCRIPT_DIR/../play.sh" ]]; then
    cd -- "$_BB_SCRIPT_DIR/.."
    _BB_RUN_SH_REL="scripts/run.sh"
else
    cd -- "$_BB_SCRIPT_DIR"
fi
if [[ ${1:-} == --software ]]; then
    shift
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then
        for candidate in /run/opengl-driver/share/vulkan/icd.d/lvp_icd*.json /usr/share/vulkan/icd.d/lvp_icd*.json; do
            if [[ -f $candidate ]]; then export VK_DRIVER_FILES=$candidate; break; fi
        done
    fi
    if [[ -z ${VK_DRIVER_FILES:-} ]]; then echo 'Lavapipe not found; set VK_DRIVER_FILES.' >&2; exit 1; fi
    export VK_LOADER_LAYERS_DISABLE='~implicit~'
fi
# BB_PREBUILT=1 (packaged builds, the AppImage): out/bb-probe and its GPU library are installed
# next to this script; nothing is built and no nix-shell is needed.
# BB_DATA_DIR: writable directory for the generated files (out/), saves (user/) and bbport.ini;
# by default RECOMPLAUNCHER_DATA (when set by RecompLauncher) or this directory.
data=${BB_DATA_DIR:-${RECOMPLAUNCHER_DATA:-.}}
export BB_DATA_DIR="$data"
out=$data/out
mkdir -p "$out"
export BB_CONFIG=${BB_CONFIG:-$data/bbport.ini}
if [[ -z ${BB_RECIPE_CATALOG:-} && -f "$PWD/data/shader_recipes.bbrc" ]]; then
    export BB_RECIPE_CATALOG="$PWD/data/shader_recipes.bbrc"
fi
# GPU paths are initialized when libbbgpu is loaded, before bbgpu_init receives --user.
# Select the same user directory now, including for an AppImage or a separate save profile.
export BB_GPU_USER_DIR=${BB_GPU_USER_DIR:-${BB_USER_DIR:-$data/user}}
# The drivers' own shader caches keep compiled pipelines between sessions (the port's cache gives
# them the shaders again at startup): NVIDIA's without its cleanup and with room for the game's
# pipelines (as Steam sets it), Mesa's with more room than its default.
export __GL_SHADER_DISK_CACHE=${__GL_SHADER_DISK_CACHE:-1}
export __GL_SHADER_DISK_CACHE_SKIP_CLEANUP=${__GL_SHADER_DISK_CACHE_SKIP_CLEANUP:-1}
export __GL_SHADER_DISK_CACHE_SIZE=${__GL_SHADER_DISK_CACHE_SIZE:-10737418240}
export MESA_SHADER_CACHE_MAX_SIZE=${MESA_SHADER_CACHE_MAX_SIZE:-4G}
# Avoid implicit Vulkan layers that hide NVIDIA dGPUs on Ryzen laptops or crash amdvlk under Steam.
export DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1=${DISABLE_LAYER_AMD_SWITCHABLE_GRAPHICS_1:-1}
export DISABLE_VK_LAYER_VALVE_steam_fossilize_1=${DISABLE_VK_LAYER_VALVE_steam_fossilize_1:-1}
mkdir -p "$BB_GPU_USER_DIR"
# FSR 4 v07 and 4.1.1 assets: support both clean release data/fsr4_shaders and dev-repo fsr4_shaders.
if [[ -z ${BB_FSR4_DIR:-} ]]; then
    if [[ -d data/fsr4_shaders ]]; then
        export BB_FSR4_DIR="$PWD/data/fsr4_shaders"
    elif [[ -d fsr4_shaders ]]; then
        export BB_FSR4_DIR="$PWD/fsr4_shaders"
    fi
fi
if [[ -z ${BB_FSR411_DIR:-} && ! -d fsr4_411 && -d $data/fsr4_411 ]]; then
    export BB_FSR411_DIR=$data/fsr4_411
fi
if [[ -z ${BB_PREBUILT:-} && ! -f build.sh && ( -x $out/bb-vulkan || -x $out/bb-probe ) ]]; then
    export BB_PREBUILT=1
fi
# Ensure Wayland taskbar icon association for the game window (SDL_HINT_APP_ID=bloodborne-vulkan).
# Skip writing outside {install}/{data} when launched under RecompLauncher.
if [[ ${RECOMPLAUNCHER:-0} != 1 && -n ${HOME:-} ]]; then
    bb_icon=""
    for ic in "$PWD/launcher/bloodborne.png" "$PWD/packaging/bbport.png"; do
        [[ -f $ic ]] && { bb_icon=$ic; break; }
    done
    if [[ -n $bb_icon ]]; then
        bb_apps="${XDG_DATA_HOME:-$HOME/.local/share}/applications"
        if [[ ! -f "$bb_apps/bloodborne-vulkan.desktop" ]]; then
            mkdir -p "$bb_apps" 2>/dev/null || true
            cat > "$bb_apps/bloodborne-vulkan.desktop" 2>/dev/null <<EOF || true
[Desktop Entry]
Type=Application
Name=Bloodborne Vulkan Remaster
Icon=$bb_icon
Exec=$PWD/play.sh
StartupWMClass=bloodborne-vulkan
NoDisplay=true
EOF
        fi
    fi
fi
if [[ -z ${BB_PREBUILT:-} && -z ${BB_IN_NIX_SHELL:-} ]] && ! { command -v pkg-config >/dev/null && pkg-config --exists vulkan sdl3; } && command -v nix-shell >/dev/null; then
    args=''; if (( $# )); then args=$(printf '%q ' "$@"); fi
    exec env BB_IN_NIX_SHELL=1 nix-shell shell.nix --run "bash $_BB_RUN_SH_REL $args"
fi
# BB_SAVE_LOG=1 (launcher: "Save the log and statistics to a file"): this run's output and its
# per-frame statistics also go to $data/logs/<time>.log, .frames.csv and .readbacks.csv.
if [[ ${BB_SAVE_LOG:-} == 1 ]]; then
    logs=$data/logs
    mkdir -p "$logs"
    printf -v stamp '%(%Y%m%d_%H%M%S)T' -1
    if [[ ${BB_CSV_LOG:-0} == 1 ]]; then
        export BB_FRAME_STATS=${BB_FRAME_STATS:-1}
        export BB_FRAME_LOG=${BB_FRAME_LOG:-$logs/$stamp.frames.csv}
        export BB_READBACK_LOG=${BB_READBACK_LOG:-$logs/$stamp.readbacks.csv}
    fi
    echo "Log: $logs/$stamp.log"
    # A descriptor bash picks (10 and up), not 3: the AppImage's runtime keeps its mount for as
    # long as the program holds an inherited pipe (the first free descriptor, 3); with --play
    # this script replaced the launcher, and closing that pipe unmounted the store under it
    # ("python3: Software caused connection abort").
    exec {log_fd}>"$logs/$stamp.log"
    export BB_LOG_TIMESTAMPS=1
    _bb_t0_ms=0
    if [[ -n ${EPOCHREALTIME:-} ]]; then
        # Split on any non-ASCII-digit decimal separator ('.', ',', etc.) so comma-decimal
        # locales (e.g. de_DE/fr_FR/es_ES/ru_RU, even under LC_ALL) never break bash arithmetic.
        _bb_er=$EPOCHREALTIME
        _bb_sec=${_bb_er%%[^0123456789]*}
        _bb_frac=${_bb_er#"$_bb_sec"}
        _bb_frac=${_bb_frac#?}
        _bb_t0_ms=$(( 10#${_bb_sec:-0} * 1000 + 10#${_bb_frac:-0} / 1000 ))
    fi
    # Bash builtins only (the AppImage's PATH has no tee/date/awk): millisecond wall + elapsed timer.
    exec > >(
        while IFS= read -r line || [[ -n $line ]]; do
            if [[ -n ${EPOCHREALTIME:-} ]]; then
                _er=$EPOCHREALTIME
                _sec=${_er%%[^0123456789]*}
                _frac=${_er#"$_sec"}
                _frac=${_frac#?}
                _ms=$(( 10#${_frac:-0} / 1000 ))
                _now_ms=$(( 10#${_sec:-0} * 1000 + _ms ))
                _el=$(( _now_ms - _bb_t0_ms ))
                (( _el < 0 )) && _el=0
                printf -v _ts '%(%H:%M:%S)T.%03d +%d.%03ds' "$_sec" "$_ms" "$(( _el / 1000 ))" "$(( _el % 1000 ))"
            else
                printf -v _ts '%(%H:%M:%S)T' -1
            fi
            printf '[%s] %s\n' "$_ts" "$line"
            printf '[%s] %s\n' "$_ts" "$line" >&$log_fd
        done
    ) 2>&1
fi
if [[ -z ${PYTHON:-} ]]; then
    PYTHON=$(command -v python3 || true)
    if [[ -z $PYTHON ]]; then
        for candidate in /nix/store/*-python3-*/bin/python3; do
            if [[ -x $candidate ]]; then PYTHON=$candidate; break; fi
        done
    fi
fi
if [[ -z ${PYTHON:-} ]]; then echo 'Install Python 3 or set PYTHON.' >&2; exit 1; fi
# BB_GAME_DIR: the game's folder (eboot.bin, sce_module, ...); read bbport.ini or scan up to 3 parent levels.
if [[ -z ${BB_GAME_DIR:-} && -f $BB_CONFIG ]]; then
    while IFS= read -r _line || [[ -n $_line ]]; do
        _line=${_line%$'\r'}
        if [[ $_line =~ ^[[:space:]]*game_dir[[:space:]]*=[[:space:]]*(.+[^[:space:]])[[:space:]]*$ ]]; then
            _cand=${BASH_REMATCH[1]}
            if [[ -f $_cand/eboot.bin ]]; then
                BB_GAME_DIR=$_cand
            fi
        fi
    done < "$BB_CONFIG"
fi
if [[ -z ${BB_GAME_DIR:-} ]]; then
    _bb_cur=$PWD
    for _lvl in 0 1 2 3; do
        for _name in CUSA03173 CUSA00900 CUSA00207 CUSA01363 game Bloodborne/CUSA03173 Bloodborne/CUSA00900 Bloodborne/game; do
            if [[ -f $_bb_cur/$_name/eboot.bin ]]; then
                BB_GAME_DIR=$(realpath "$_bb_cur/$_name")
                break 2
            fi
        done
        for _sub in "$_bb_cur"/*; do
            [[ -d $_sub ]] || continue
            _bn=${_sub##*/}
            case $_bn in
                .*|out|bin|logs|user|patches|scripts|gpu|mods|launcher|launcher_v2|data|fsr4_shaders|licenses|server|online|tools|dantelion_gx|third_party|build_gpu|build_win32_gpu) continue ;;
            esac
            if [[ -f $_sub/eboot.bin ]]; then
                BB_GAME_DIR=$(realpath "$_sub")
                break 2
            fi
            for _name in CUSA03173 CUSA00900 CUSA00207 CUSA01363 game; do
                if [[ -f $_sub/$_name/eboot.bin ]]; then
                    BB_GAME_DIR=$(realpath "$_sub/$_name")
                    break 3
                fi
            done
        done
        _bb_next=${_bb_cur%/*}
        [[ -z $_bb_next ]] && _bb_next=/
        [[ $_bb_next == "$_bb_cur" ]] && break
        _bb_cur=$_bb_next
    done
fi
game=${BB_GAME_DIR:-../CUSA03173}
if [[ ! -f $game/eboot.bin ]]; then echo "No eboot.bin in $game (set BB_GAME_DIR or select the game folder in bb-launcher)." >&2; exit 1; fi
original_game=$game
if [[ -n ${BB_PROBE:-} ]]; then caps=$(dirname -- "$BB_PROBE")/bb-gpu-capabilities
elif [[ -n ${BB_PREBUILT:-} && -x bin/bb-gpu-capabilities ]]; then caps=bin/bb-gpu-capabilities
else caps=out/bb-gpu-capabilities; fi
fps=${BB_FPS:-uncap}
gpu_vendor= gpu_name=
_PREP_USED=0
if [[ -f scripts/launch_prep.py ]]; then
    _prep_env_file="$out/.launch_env.$$.sh"
    "$PYTHON" scripts/launch_prep.py \
        --game "$game" --data "$data" --out "$out" \
        --config "$BB_CONFIG" --user "${BB_USER_DIR:-$data/user}" \
        --caps "$caps" --shell-env "$_prep_env_file"
    if [[ -f "$_prep_env_file" ]]; then
        # shellcheck disable=SC1090
        source "$_prep_env_file"
        rm -f "$_prep_env_file"
        game=$_PREP_GAME
        gpu_vendor=${_PREP_GPU_VENDOR:-}
        gpu_name=${_PREP_GPU_NAME:-}
        if [[ -n ${_PREP_MOD_GAME:-} ]]; then
            mod_game=$_PREP_MOD_GAME
            trap '"$PYTHON" -c '\''import shutil,sys; shutil.rmtree(sys.argv[1])'\'' "$mod_game"' EXIT
        fi
        _PREP_USED=1
    fi
fi
if [[ $_PREP_USED == 0 ]]; then
if [[ ${BB_ONLINE:-0} == 1 && ${BB_NET_BACKEND:-} == yharnam_together && -f scripts/coop_setup.py ]]; then
    BB_COOP_EVENTS_DIR=$("$PYTHON" scripts/coop_setup.py prepare-events --game "$game" --user "${BB_USER_DIR:-$data/user}") || true
    export BB_COOP_EVENTS_DIR
else
    unset BB_COOP_EVENTS_DIR
fi
game=$("$PYTHON" scripts/mods.py "$game" --out "$out" \
    --mods-dir "${BB_MODS_DIR:-$data/mods}" --config "${BB_MODS_CONFIG:-$data/mods.json}" \
    --enabled "${BB_MODS_ENABLED:-1}")
# A private merged view lasts for this launch, including restarts. Cleanup only our own view.
if [[ $game != "$(realpath "$original_game")" && $(basename -- "$game") == mod-game-* ]]; then
    mod_game=$game
    trap '"$PYTHON" -c '\''import shutil,sys; shutil.rmtree(sys.argv[1])'\'' "$mod_game"' EXIT
fi
if "$PYTHON" scripts/check_boot_cache.py "$game" --out "$out"; then
    echo "[bb_vulkan] Boot image cache hit: ${out/#$HOME/\~}/boot-linked.bin (skipped prepare/link)"
else
    "$PYTHON" scripts/prepare.py "$game" --out "$out"
    "$PYTHON" scripts/link_libc.py "$game" --out "$out"
    "$PYTHON" scripts/link_modules.py "$game" --out "$out"
    "$PYTHON" scripts/check_boot_cache.py "$game" --out "$out" --write
fi
"$PYTHON" scripts/content_profile.py "$game" --out "$out" --sku "${BB_CONTENT_SKU:-full}"
# Sizes chosen below for the previous launch are recomputed after an in-game restart.
if [[ ${BB_AUTO_RENDER_RES:-} == 1 ]]; then
    unset BB_RENDER_RES BB_OUTPUT_RES BB_AUTO_RENDER_RES
fi
# output_res=auto (and no key, the default): query the monitor's native resolution so patches.py
# patches the whole engine + Yebis2 post-process to true native 1440p/4K instead of 1080p live fallback.
_out_res=auto
if [[ -f $BB_CONFIG ]]; then
    while IFS= read -r _line || [[ -n $_line ]]; do
        _line=${_line%$'\r'}
        if [[ $_line =~ ^[[:space:]]*output_res[[:space:]]*=[[:space:]]*([^[:space:]]+) ]]; then
            _out_res=${BASH_REMATCH[1]}
        fi
    done < "$BB_CONFIG"
fi
if [[ ${_out_res,,} == auto && -z ${BB_MONITOR_SIZE:-} && -x $caps ]]; then
    _wanted=${BB_DISPLAY:-}
    _idx=0
    _first_mon=""
    while IFS=$'\t' read -r _dname _dsize _dprim; do
        [[ -n $_dsize ]] || continue
        _idx=$(( _idx + 1 ))
        [[ -z $_first_mon ]] && _first_mon=$_dsize
        if [[ -n $_wanted ]]; then
            if [[ $_wanted == "$_dname" || $_wanted == "$_idx" ]]; then
                export BB_MONITOR_SIZE=$_dsize
                break
            fi
        elif [[ $_dprim == 1 ]]; then
            export BB_MONITOR_SIZE=$_dsize
            break
        fi
    done < <("$caps" --displays 2>/dev/null || true)
    if [[ -z ${BB_MONITOR_SIZE:-} && -n $_first_mon ]]; then
        export BB_MONITOR_SIZE=$_first_mon
    fi
    if [[ -n ${BB_MONITOR_SIZE:-} ]]; then
        echo "Output: the monitor's resolution, $BB_MONITOR_SIZE (output_res=auto)"
    fi
fi
if [[ -z ${BB_RENDER_RES:-} ]]; then
    read -r scaled_render scaled_output < <("$PYTHON" scripts/patches.py --print-scaled --settings "$BB_CONFIG") || true
fi
live=0
if [[ -n ${scaled_output:-} ]]; then
    live=${BB_LIVE_RES:-}
    # Bash builtins only: the AppImage's PATH has no sed/grep (a missing one ended run.sh silently).
    if [[ -z $live && -f $BB_CONFIG ]]; then
        while IFS= read -r line || [[ -n $line ]]; do
            [[ $line =~ ^live_resolution=([01]|auto)$ ]] && live=${BASH_REMATCH[1]}
        done < "$BB_CONFIG"
    fi
    if [[ $live == auto ]]; then
        live=$("$caps" --live-resolution 2> >(while IFS= read -r line; do
            [[ $line == *MANGOHUD* ]] || printf '%s\n' "$line"; done >&2)) || live=0
    fi
    [[ $live == 1 ]] || live=0
fi
if [[ $live == 1 ]]; then
    echo "Output ${scaled_output}: live resolution changes (live_resolution=0: startup patch)"
elif [[ -n ${scaled_output:-} ]]; then
    export BB_RENDER_RES=$scaled_render BB_OUTPUT_RES=$scaled_output BB_AUTO_RENDER_RES=1
    export BB_DMEM_MB=${BB_DMEM_MB:-9152}
    echo "Output ${scaled_output}: scene ${scaled_render}, direct memory ${BB_DMEM_MB} MiB (live_resolution=1: live changes)"
fi
# With BB_GUEST_HOOKS=0 nothing hooks the game, so the live ("hot") effects (chromatic aberration,
# DoF, motion blur, SSAO, game AA, dynamic shadows, SSR, bloom) are never applied by the engine;
# patches.py must then write them at start, otherwise the game's own defaults show (bisection runs).
if [[ ${BB_GUEST_HOOKS:-1} == 0 ]]; then export BB_HOT_EFFECTS=0; fi
"$PYTHON" scripts/patches.py --out "$out" --fps "$fps" --extra "${BB_PATCHES:-}" --settings "$BB_CONFIG" --game-dir "$game" --render-res "${BB_RENDER_RES:-}" --output-res "${BB_OUTPUT_RES:-}" \
    --patches-dir "${BB_PATCHES_DIR:-$data/patches}" --patches-config "${BB_PATCHES_CONFIG:-$data/patches.json}"
if [[ -z ${BB_PC_MODEL:-} || ( ${BB_AUTO_NOHIZ:-1} != 0 && -z ${RADV_DEBUG:-} ) ]]; then
    IFS=$'\t' read -r gpu_vendor gpu_name < <("$caps" --device 2> /dev/null) || true
fi
fi
export BB_PREUPLOAD=${BB_PREUPLOAD:-1}
# Memory model left to the port: the new one on every GPU (0.6). It goes through the layer's memory
# module: no sparse binding of the game's memory, so nothing NVIDIA-specific stalls; a driver that
# fails the startup checks (BbGuestMemory::Usable) still falls back to VRAM copies by itself.
if [[ -z ${BB_PC_MODEL:-} ]]; then
    export BB_PC_MODEL=0
fi
if [[ ${BB_PC_MODEL} == 1 ]]; then
    echo "Memory model: 0.6 in-place (${gpu_name:-GPU unknown})"
else
    echo "Memory model: 0.3 VRAM (${gpu_name:-GPU unknown}; BB_PC_MODEL=1: in-place host memory)"
fi
# GCN 3-5 under RADV (Polaris, Vega and their APUs): with HiZ, depth compression showed black
# halos and missing geometry (issues #54, #99); RADV_DEBUG=nohiz fixed it at some cost. Set
# unless RADV_DEBUG is the user's, BB_AUTO_NOHIZ=0: off.
if [[ ${BB_AUTO_NOHIZ:-1} != 0 && -z ${RADV_DEBUG:-} && $gpu_name == *"(RADV "* ]]; then
    for chip in TONGA ICELAND CARRIZO FIJI STONEY POLARIS VEGA RAVEN RENOIR; do
        if [[ $gpu_name == *"(RADV $chip"* ]]; then
            export RADV_DEBUG=nohiz
            echo "RADV: $gpu_name: RADV_DEBUG=nohiz (depth compression artifacts on GCN 3-5; BB_AUTO_NOHIZ=0: off)"
            break
        fi
    done
fi
if [[ ${BB_AS_0_3:-0} == 1 ]]; then
    export BB_GUEST_IN_PLACE=0 BB_HOST_COPY_WAITS=all BB_PRODUCER_CHECK=1
fi
export BB_GUEST_IN_PLACE=${BB_GUEST_IN_PLACE:-${BB_PC_MODEL:-0}}
# MangoHud (launcher switch: MANGOHUD=1) must be drawn once. Two overlays on top of each other
# showed doubled, offset text: the Steam Deck's performance overlay (mangoapp, game mode) plus the
# in-game layer, or the AppImage's bundled layer plus a system MangoHud (the layer names differ,
# so the Vulkan loader loads both).
if [[ ${MANGOHUD:-0} == 1 ]]; then
    if pgrep -x mangoapp > /dev/null 2>&1; then
        echo "MangoHud: Steam's performance overlay is on; the in-game MangoHud stays off"
        unset MANGOHUD
        export DISABLE_MANGOHUD=1
    elif grep -qs '"VK_LAYER_MANGOHUD' /usr/share/vulkan/implicit_layer.d/*.json \
            /etc/vulkan/implicit_layer.d/*.json \
            "${XDG_DATA_HOME:-$HOME/.local/share}"/vulkan/implicit_layer.d/*.json; then
        # The system's own MangoHud (and its config) is used; the bundled one is skipped.
        export VK_LOADER_LAYERS_DISABLE=${VK_LOADER_LAYERS_DISABLE:+$VK_LOADER_LAYERS_DISABLE,}VK_LAYER_MANGOHUD_overlay_64_x86_64
    fi
fi
# Write tracking with userfaultfd write-protection instead of mprotect (no address-space write lock:
# a streaming burst re-protected thousands of pages, ~10-20 ms); falls back to mprotect when the
# kernel lacks it. Off by default for now: the Steam Deck crashed 4 times in 9 minutes with it
# (2026-10-04, PM4 type 0 = zeroed command buffers, heap corruption); 1 turns it on.
export BB_UFFD=${BB_UFFD:-0}
# The command buffers of each submission are copied when the game submits them and decoded from
# the copy: while an area loads the game reused that memory before the GPU thread got to it
# ("Unimplemented PM4 type 0" a few seconds after loading a save). 0 decodes guest memory.
export BB_COPY_GPU_BUFFERS=${BB_COPY_GPU_BUFFERS:-1}
# A guest write next to small GPU outputs the GPU is still writing (counters, compute results,
# up to BB_GPU_WRITE_TWINS_MAX bytes per page) does not wait for the GPU (BufferCache twins).
export BB_GPU_WRITE_TWINS=${BB_GPU_WRITE_TWINS:-1} BB_GPU_WRITE_TWINS_MAX=${BB_GPU_WRITE_TWINS_MAX:-65536}
export BB_BREADCRUMBS=${BB_BREADCRUMBS:-0}
export BB_READBACKS=${BB_READBACKS:-1}
export BB_FPS_LIMIT=${BB_FPS_LIMIT:-0}
if [[ -z ${BB_VBLANK_HZ:-} ]]; then
    case $fps in uncap) export BB_VBLANK_HZ=1000 ;; 90) export BB_VBLANK_HZ=90 ;; *) export BB_VBLANK_HZ=60 ;; esac
fi
# FSR 4: faster post passes next to the downloaded ones (incremental; tools/fsr4_optimize.sh).
if [[ -z ${BB_PREBUILT:-} && -d fsr4_shaders ]] && command -v spirv-cross >/dev/null; then
    bash tools/fsr4_optimize.sh || echo 'FSR 4: optimized post passes not built' >&2
fi
if [[ -n ${BB_PREBUILT:-} ]]; then
    if [[ -n ${BB_PROBE:-} ]]; then probe=$BB_PROBE
    elif [[ -x bin/bb-vulkan ]]; then probe=bin/bb-vulkan
    elif [[ -x out/bb-vulkan ]]; then probe=out/bb-vulkan
    elif [[ -x bin/bb-probe ]]; then probe=bin/bb-probe
    else probe=out/bb-probe; fi
else
    bash build.sh
    probe=${BB_PROBE:-out/bb-vulkan}  # BB_PROBE: a wrapper (gdb) around it
fi
# Online play (BB_ONLINE=1, launcher: Online; the online module gpu/bbnet): the game's own server
# goes to the community server, summon signs to the shadNet WebAPI (scripts/online.py).
if [[ ${BB_ONLINE:-0} == 1 && ${BB_NET_BACKEND:-} == local_chalice ]]; then
    # Built-in C++20 Offline Chalice Glyph Server (inside libbbnet20.so, 127.0.0.1 loopback only).
    export BB_NET_GEN=20
    unset BB_BBSC BB_SHADNET_SERVER BB_SHADNET_WEBAPI BB_SHADNET_NPID BB_SHADNET_PASSWORD BB_SHADNET_TOKEN
    if [[ -z ${BB_NET_MODULE:-} ]]; then
        if [[ -n ${BB_PREBUILT:-} && -f $PWD/bin/gpu/libbbnet20.so ]]; then BB_NET_MODULE=$PWD/bin/gpu/libbbnet20.so; else BB_NET_MODULE=$PWD/out/gpu/libbbnet20.so; fi
        export BB_NET_MODULE
    fi
elif [[ ${BB_ONLINE:-0} == 1 && ${BB_NET_BACKEND:-} == yharnam_together ]]; then
    # Yharnam Together Seamless Co-op (isolated libbbcoop.so + local/LAN C++20 bb-coop-server).
    unset BB_BBSC
    if [[ -z ${BB_NET_MODULE:-} ]]; then
        if [[ -n ${BB_PREBUILT:-} && -f $PWD/bin/gpu/libbbcoop.so ]]; then BB_NET_MODULE=$PWD/bin/gpu/libbbcoop.so
        else BB_NET_MODULE=$PWD/out/gpu/libbbcoop.so; fi
        export BB_NET_MODULE
    fi
    user_data=${BB_USER_DIR:-$data/user}
    if [[ $_PREP_USED == 1 && -n ${_PREP_COOP_NICK:-} ]]; then
        _coop_mode=$_PREP_COOP_MODE
        _coop_host=${_PREP_COOP_HOST:-127.0.0.1}
        _coop_nick=$_PREP_COOP_NICK
        _coop_pass=$_PREP_COOP_PASS
        _coop_noglow=$_PREP_COOP_NOGLOW
    else
        IFS=$'\t' read -r _coop_mode _coop_host _coop_nick _coop_pass _coop_noglow < <("$PYTHON" scripts/coop_setup.py ensure-identity --config "$BB_CONFIG")
        _coop_host=${_coop_host:-127.0.0.1}
    fi
    export SHADPS4_BLOODBORNE_SEAMLESS_COOP=1
    export SHADPS4_BLOODBORNE_RE_TRACE=0
    export SHADPS4_BLOODBORNE_SEND_PACE=1
    export BB_SHADNET_SERVER="${BB_SHADNET_SERVER:-${_coop_host}:31314}"
    export BB_SHADNET_WEBAPI="${BB_SHADNET_WEBAPI:-http://${_coop_host}:31315}"
    export BB_SHADNET_NPID="${BB_SHADNET_NPID:-$_coop_nick}"
    export BB_SHADNET_PASSWORD="${BB_SHADNET_PASSWORD:-$_coop_pass}"
    if [[ $_coop_noglow == 1 ]]; then
        export SHADPS4_BLOODBORNE_NO_PHANTOM_GLOW=1
    else
        unset SHADPS4_BLOODBORNE_NO_PHANTOM_GLOW
    fi
    # Always keep the local C++20 bb-coop-server ready on 127.0.0.1 so Play Online succeeds
    # immediately even if a remote host IP is offline, and live Host <-> Join by IP switching works.
    if [[ $_PREP_USED == 1 && ${_PREP_LOCAL_SRV_READY:-0} == 1 ]]; then
        _local_srv_ready=1
        echo "Co-op: using running Yharnam Together server on 127.0.0.1 (target=$_coop_host, as $_coop_nick)"
        export SHADPS4_HTTP_HOST_OVERRIDES_JSON="$_PREP_OVERRIDES_JSON"
    else
        _srv_bin="${_PREP_SRV_BIN:-}"
        _local_srv_ready=0
        if [[ -z $_srv_bin ]]; then
            for _cand in "$PWD/out/server/bb-coop-server" "$PWD/bin/server/bb-coop-server" "$PWD/server/bb-coop-server"; do
                [[ -x $_cand ]] && { _srv_bin=$_cand; break; }
            done
        fi
        if [[ -n $_srv_bin ]] && ! (exec 3<>/dev/tcp/127.0.0.1/31315) 2>/dev/null; then
            _srv_data="${_PREP_SRV_DATA:-}"
            [[ -n $_srv_data ]] || _srv_data=$("$PYTHON" scripts/coop_setup.py stage-server --server-dir "$(dirname -- "$_srv_bin")" --user "$user_data")
            mkdir -p "$user_data/logs"
            ( cd "$_srv_data" && QT_FORCE_STDERR_LOGGING=1 QT_LOGGING_RULES='*.debug=false' \
                "$_srv_bin" > "$user_data/logs/coop-server.log" 2>&1 &
              _spid=$!
              _gpid=$$
              while kill -0 "$_gpid" 2>/dev/null && kill -0 "$_spid" 2>/dev/null; do sleep 2; done
              kill "$_spid" 2>/dev/null || true ) &
            for _i in {1..150}; do
                if (exec 3<>/dev/tcp/127.0.0.1/31315) 2>/dev/null && (exec 3<>/dev/tcp/127.0.0.1/20443) 2>/dev/null; then
                    _local_srv_ready=1
                    break
                fi
                sleep 0.02
            done
            echo "Co-op: Yharnam Together local/LAN server ready on :31313-31315, :20443 (target=$_coop_host, as $_coop_nick)"
        elif (exec 3<>/dev/tcp/127.0.0.1/31315) 2>/dev/null && (exec 3<>/dev/tcp/127.0.0.1/20443) 2>/dev/null; then
            _local_srv_ready=1
            echo "Co-op: using running Yharnam Together server on 127.0.0.1 (target=$_coop_host, as $_coop_nick)"
        fi
        if [[ $_PREP_USED == 1 && $_local_srv_ready == 1 && -n ${_PREP_OVERRIDES_JSON:-} ]]; then
            export SHADPS4_HTTP_HOST_OVERRIDES_JSON="$_PREP_OVERRIDES_JSON"
        else
            _override_host="$_coop_host"
            if [[ $_local_srv_ready == 1 ]]; then
                _override_host="127.0.0.1"
            fi
            SHADPS4_HTTP_HOST_OVERRIDES_JSON=$("$PYTHON" scripts/coop_setup.py write-overrides --host "$_override_host" --user "$user_data")
            export SHADPS4_HTTP_HOST_OVERRIDES_JSON
        fi
    fi
elif [[ ${BB_ONLINE:-0} == 1 && -f scripts/online.py ]]; then
    # The shadPS4 0.20 module (gpu/bbnet20) answers both pools: Seamless Hunt (shadNet with BBSC) and
    # The Hunter's Dream (BB_NET_BACKEND=thd, without BBSC). BB_NET_GEN=19: the older shadp2p module
    # (gpu/bbnet) with BBSC, kept as a fallback.
    export BB_NET_GEN=${BB_NET_GEN:-20}
    if [[ ${BB_NET_BACKEND:-} == thd ]]; then
        BB_NET_GEN=20
        unset BB_BBSC
    fi
    if [[ $BB_NET_GEN == 20 && -z ${BB_NET_MODULE:-} ]]; then
        if [[ -n ${BB_PREBUILT:-} && -f $PWD/bin/gpu/libbbnet20.so ]]; then BB_NET_MODULE=$PWD/bin/gpu/libbbnet20.so; else BB_NET_MODULE=$PWD/out/gpu/libbbnet20.so; fi
        export BB_NET_MODULE
    fi
    export BB_SHADNET_SERVER=${BB_SHADNET_SERVER:-play.seamlesshunt.com:31313}
    # HTTPS needs CA certificates: OpenSSL from Nix looks only in its own store path (the
    # packaged wrapper brings a bundle; from source the system's is taken).
    if [[ ! -r ${SSL_CERT_FILE:-} ]]; then
        for bundle in "${NIX_SSL_CERT_FILE:-}" /etc/ssl/certs/ca-certificates.crt /etc/pki/tls/certs/ca-bundle.crt /etc/ssl/cert.pem /etc/ssl/ca-bundle.pem; do
            [[ -n $bundle && -r $bundle ]] && { export SSL_CERT_FILE=$bundle; break; }
        done
    fi
    [[ -n ${BB_SHADNET_WEBAPI:-} ]] || export BB_SHADNET_WEBAPI=http://${BB_SHADNET_SERVER%:*}:31315
    # BBSC: its game server on this PC when the server's own does not answer (online.py
    # bbsc-local). It lives as long as the game: a watcher stops it when this process (exec'd into
    # the game below) is gone. Messages and bloodstains are then this PC's only.
    if [[ ${BB_BBSC:-0} == 1 && -f scripts/bbsc_gameserver/bbsc_gameserver.py ]]; then
        bbsc_shadnet=$("$PYTHON" scripts/online.py bbsc-local) || bbsc_shadnet=
        if [[ -n $bbsc_shadnet ]]; then
            bbsc_dir=${BB_USER_DIR:-$data/user}/bbsc
            mkdir -p "$bbsc_dir/logs"
            game_pid=$$
            if ! (exec 3<>/dev/tcp/127.0.0.1/20443) 2>/dev/null; then
                ( "$PYTHON" scripts/bbsc_gameserver/bbsc_gameserver.py --shadnet "$bbsc_shadnet" \
                      --host 127.0.0.1 --port 20443 --relay-port 0 --no-bbhost --no-playlog \
                      --data "$bbsc_dir/online-data.json" --log-dir "$bbsc_dir/logs" \
                      > "$bbsc_dir/logs/gameserver-console.log" 2>&1 &
                  server_pid=$!
                  while kill -0 "$game_pid" 2>/dev/null && kill -0 "$server_pid" 2>/dev/null; do sleep 2; done
                  kill "$server_pid" 2>/dev/null ) &
                echo "Co-op: BBSC game server on 127.0.0.1:20443 (summons -> $bbsc_shadnet:31315)"
            else
                echo "Co-op: a game server answers on 127.0.0.1:20443 already: used"
            fi
            export BB_COMMUNITY_SERVER=http://127.0.0.1
        fi
    fi
    user_data=${BB_USER_DIR:-$data/user}
    if [[ ${BB_NET_BACKEND:-} == thd ]]; then
        # The Hunter's Dream (bbhost's protocol): the account comes from the launcher's Discord sign-in.
        if [[ -z ${BB_THD_TOKEN:-} || -z ${BB_THD_ONLINE_ID:-} ]]; then
            echo "The Hunter's Dream: not signed in (launcher: Online -> Sign in with Discord)." >&2; exit 1
        fi
        thd_out=$("$PYTHON" scripts/online.py thd-overrides --user "$user_data") || exit 1
        SHADPS4_HTTP_HOST_OVERRIDES_JSON=$(sed -n 1p <<<"$thd_out")
        thd_base=$(sed -n 2p <<<"$thd_out")
        export SHADPS4_HTTP_HOST_OVERRIDES_JSON BB_THD_SERVER=${BB_THD_SERVER:-$thd_base:18671} BB_THD_AUTH=${BB_THD_AUTH:-$thd_base}
        unset BB_SHADNET_SERVER BB_SHADNET_WEBAPI BB_SHADNET_NPID BB_SHADNET_PASSWORD BB_SHADNET_TOKEN
    else
        SHADPS4_HTTP_HOST_OVERRIDES_JSON=$("$PYTHON" scripts/online.py overrides --user "$user_data") || true
        export SHADPS4_HTTP_HOST_OVERRIDES_JSON
    fi
fi
# Self-healing online module (Offline Chalice 127.0.0.1, co-op, Seamless Hunt): a rolling distro
# update (CachyOS/Arch protobuf 36.1 -> 36.2, abseil, ...) removed the exact SONAMEs the module was
# linked against, so dlopen failed and the game fell back to offline ("Unable to connect").
#  1. A newer dev build (build_gpu) whose deps all resolve replaces a stale deployed copy.
#  2. The distro-versioned deps (protobuf, utf8_validity, abseil) are pinned next to the module;
#     its RUNPATH starts with $ORIGIN, so later system updates can no longer break it.
bb_heal_net_module() {
    local mod=$1 dir name fresh
    [[ -n $mod && -f $mod ]] && command -v ldd >/dev/null 2>&1 || return 0
    mod=$(readlink -f "$mod"); dir=$(dirname "$mod"); name=$(basename "$mod")
    fresh=$PWD/build_gpu/$name

    local mod_ldd="" mod_broken=0
    if [[ ! -s $mod ]] || { command -v readelf >/dev/null 2>&1 && ! readelf -h "$mod" >/dev/null 2>&1; }; then
        mod_broken=1
    elif ! mod_ldd=$(ldd "$mod" 2>/dev/null); then
        mod_broken=1
    fi

    if [[ -s $fresh && $(readlink -f "$fresh") != "$mod" ]]; then
        local fresh_ldd=""
        if { ! command -v readelf >/dev/null 2>&1 || readelf -h "$fresh" >/dev/null 2>&1; } &&
           fresh_ldd=$(ldd "$fresh" 2>/dev/null) &&
           [[ $fresh_ldd != *'not found'* ]]; then
            if (( mod_broken )) || [[ $fresh -nt $mod || $mod_ldd == *'not found'* ]]; then
                cp -f "$fresh" "$mod" && echo "Online module: refreshed $name from build_gpu"
                mod_broken=0
                mod_ldd=$fresh_ldd
            fi
        fi
    fi

    if (( mod_broken )); then
        echo "WARNING: online module $name is empty or corrupted ELF ($mod); rebuild it (bash build.sh) or reinstall the release" >&2
        return 0
    fi

    local soname path
    while read -r soname path; do
        [[ -f $dir/$soname ]] || cp -fL "$path" "$dir/$soname" 2>/dev/null || true
    done < <(awk '$2 == "=>" && $3 ~ /^\// && $1 ~ /^lib(protobuf|utf8_validity|absl_)/ {print $1, $3}' <<<"$mod_ldd")

    local missing
    missing=$(awk '/not found/ {print $1}' <<<"$mod_ldd" | tr '\n' ' ')
    if [[ -n $missing ]]; then
        echo "WARNING: online module $name cannot load (missing: $missing); rebuild it (bash build.sh) or reinstall the release" >&2
    fi
}
if [[ ${BB_ONLINE:-0} == 1 ]]; then
    bb_heal_net_module "${BB_NET_MODULE:-}"
fi
probe_args=("$out/boot-linked.bin" --content-profile "$out/content.bin" --patches "$out/patches.bin" --app0 "$game" --user "${BB_USER_DIR:-$data/user}" --timeout "${BB_TIMEOUT:-0}" "$@")
bb_shm_file=""
if [[ ${BB_NO_CRASH_WATCHER:-0} != 1 ]]; then
    if [[ -d /dev/shm && -w /dev/shm ]]; then
        bb_shm_file="/dev/shm/bb_crash_shm_$$.bin"
    else
        bb_shm_file="/tmp/bb_crash_shm_$$.bin"
    fi
    export BB_CRASH_SHM_FILE="$bb_shm_file"
fi
bb_report_external_crash() {
    local code=$1
    local shm=$2
    local logs_dir="$data/logs"
    [[ -n $shm && -f $shm && $code -ne 0 ]] || return 0
    command -v "$PYTHON" >/dev/null 2>&1 || return 0
    "$PYTHON" - "$code" "$shm" "$logs_dir" <<'BB_CRASH_EOF' || true
import datetime, os, signal, struct, sys

code = int(sys.argv[1])
shm_path = sys.argv[2]
logs_dir = sys.argv[3]
try:
    raw = open(shm_path, "rb").read()
except OSError:
    sys.exit(0)
if len(raw) < 512 + 128 * 256:
    sys.exit(0)
magic, ver, pid, boot_sec, clean_exit, in_proc, frame_cnt, has_pos, px, py, pz, _, write_idx = struct.unpack_from(
    "<QIIQIIIIfffIQ", raw, 0
)
if magic != 0x4242435253484D31 or ver != 1:
    sys.exit(0)
if clean_exit != 0 or in_proc != 0:
    sys.exit(0)

def cstr(b):
    i = b.find(b"\x00")
    return (b[:i] if i >= 0 else b).decode("utf-8", "replace")

tag = cstr(raw[64:96]) or "unknown"
commit = cstr(raw[96:128]) or "unknown"
sig_note = ""
if code > 128:
    sig_num = code - 128
    try:
        sig_name = signal.Signals(sig_num).name
    except ValueError:
        sig_name = f"SIG({sig_num})"
    sig_note = f" ({sig_name}" + (" - possible OOM killer or external kill)" if sig_num == 9 else ")")
elif code == 23:
    sig_note = " (BBGPU_ASSERTION_FAILED)"

os.makedirs(logs_dir, exist_ok=True)
stamp = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
out_path = os.path.join(logs_dir, f"crash-external-{stamp}.log")
entries = []
for i in range(128):
    off = 512 + i * 256
    seq, t_us, fr, tid = struct.unpack_from("<QQII", raw, off)
    if seq != 0 and (seq & 1) == 0:
        th = cstr(raw[off + 24 : off + 44])
        cat = cstr(raw[off + 44 : off + 60])
        det = cstr(raw[off + 60 : off + 228])
        entries.append((seq, t_us, fr, tid, th, cat, det))
entries.sort(key=lambda x: x[0])

with open(out_path, "w", encoding="utf-8") as f:
    f.write("=" * 80 + "\n")
    f.write("  BLOODBORNE PC VULKAN — OUT-OF-PROCESS CRASH BLACK-BOX V3 (LINUX)\n")
    f.write("=" * 80 + "\n")
    f.write(f"  Exit Code   : {code}{sig_note}\n")
    f.write(f"  Process PID : {pid}\n")
    f.write(f"  Build       : {tag} (commit {commit})\n")
    f.write(f"  Last Frame  : {frame_cnt}\n")
    if has_pos:
        f.write(f"  Player Pos  : ({px:.2f}, {py:.2f}, {pz:.2f})\n")
    f.write("  Note        : Process terminated without an in-process crash report\n")
    f.write("                (typical for SIGKILL / OOM killer, driver abort, or stack overflow).\n")
    f.write("\n" + "-" * 80 + "\n")
    f.write("  SHARED-MEMORY FLIGHT RECORDER (LAST 128 EVENTS, OLDEST -> NEWEST)\n")
    f.write("-" * 80 + "\n")
    for seq, t_us, fr, tid, th, cat, det in entries:
        f.write(f"  [+{t_us/1e6:8.3f}s f={fr:<6d} tid={tid:<6d} {th:<16.16s}] {cat:<12.12s} {det}\n")
    f.write("=" * 80 + "\n")
sys.stderr.write(f"\n[BB-WATCHER] ABNORMAL EXIT: code={code}{sig_note} -> saved {out_path}\n")
BB_CRASH_EOF
}

"$probe" "${probe_args[@]}" &
bb_child_pid=$!
trap 'kill -TERM "$bb_child_pid" 2>/dev/null || true' TERM INT
bb_status=0
wait "$bb_child_pid" || bb_status=$?
# An interrupted wait must finish the child before removing overlays or SHM.
if kill -0 "$bb_child_pid" 2>/dev/null; then wait "$bb_child_pid" || bb_status=$?; fi
if [[ $bb_status -ne 0 && -n $bb_shm_file ]]; then
    bb_report_external_crash "$bb_status" "$bb_shm_file"
fi
[[ -n $bb_shm_file ]] && rm -f "$bb_shm_file" 2>/dev/null || true
exit "$bb_status"
# Release v1.1.1
