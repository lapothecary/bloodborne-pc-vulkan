#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"

export BB_PREBUILT="${BB_PREBUILT:-1}"

# Parse optional launcher / RecompLauncher arguments (--game, --data, --play) before forwarding
# remaining engine arguments to run.sh.
_bb_fwd_args=()
while (( $# > 0 )); do
    case "$1" in
        --play)
            shift
            ;;
        --game=*)
            export BB_GAME_DIR="${1#--game=}"
            shift
            ;;
        --game)
            if (( $# >= 2 )); then
                export BB_GAME_DIR="$2"
                shift 2
            else
                shift
            fi
            ;;
        --data=*)
            export BB_DATA_DIR="${1#--data=}"
            shift
            ;;
        --data)
            if (( $# >= 2 )); then
                export BB_DATA_DIR="$2"
                shift 2
            else
                shift
            fi
            ;;
        *)
            _bb_fwd_args+=("$1")
            shift
            ;;
    esac
done

export BB_DATA_DIR="${BB_DATA_DIR:-${RECOMPLAUNCHER_DATA:-$PWD}}"

# Read launcher-persisted startup flags from bbport.ini once using pure bash builtins (0 forks).
INI_FILE="$BB_DATA_DIR/bbport.ini"
declare -A _BB_INI=()
if [[ -f "$INI_FILE" ]]; then
    while IFS= read -r _ini_line || [[ -n "$_ini_line" ]]; do
        _ini_line=${_ini_line%$'\r'}
        [[ -z "$_ini_line" || "$_ini_line" == \#* || "$_ini_line" != *=* ]] && continue
        _ik=${_ini_line%%=*}
        _iv=${_ini_line#*=}
        _ik=${_ik#"${_ik%%[![:space:]]*}"}
        _ik=${_ik%"${_ik##*[![:space:]]}"}
        _iv=${_iv#"${_iv%%[![:space:]]*}"}
        _iv=${_iv%"${_iv##*[![:space:]]}"}
        [[ -n "$_ik" && -n "$_iv" ]] && _BB_INI["$_ik"]="$_iv"
    done < "$INI_FILE"
fi
ini_val() {
    local key="$1" def="$2"
    if [[ -n ${_BB_INI[$key]+x} ]]; then
        printf '%s\n' "${_BB_INI[$key]}"
    else
        printf '%s\n' "$def"
    fi
}

# Normalize a candidate path (direct CUSA*, inside dvdroot_ps4, or parent folder containing CUSA*)
_bb_resolve_dir() {
    local raw="$1"
    [[ -n "$raw" ]] || return 1
    if [[ -f "$raw/eboot.bin" ]]; then
        realpath "$raw"
        return 0
    fi
    if [[ -f "$raw/../eboot.bin" && "$(basename -- "$raw")" == "dvdroot_ps4" ]]; then
        realpath "$raw/.."
        return 0
    fi
    local sub
    for sub in CUSA03173 CUSA00900 CUSA00207 CUSA01363 game; do
        if [[ -f "$raw/$sub/eboot.bin" ]]; then
            realpath "$raw/$sub"
            return 0
        fi
    done
    return 1
}

# Auto-detect unpacked PS4 Bloodborne dump: bbport.ini -> up to 3 parent levels + siblings -> native picker
if [[ -z ${BB_GAME_DIR:-} ]]; then
    saved_game_dir="$(ini_val game_dir "")"
    if resolved="$(_bb_resolve_dir "$saved_game_dir")"; then
        export BB_GAME_DIR="$resolved"
    fi
fi
if [[ -z ${BB_GAME_DIR:-} ]]; then
    _bb_cur="$PWD"
    for _lvl in 0 1 2 3; do
        for _name in CUSA03173 CUSA00900 CUSA00207 CUSA01363 game Bloodborne/CUSA03173 Bloodborne/CUSA00900 Bloodborne/game; do
            if [[ -f "$_bb_cur/$_name/eboot.bin" ]]; then
                export BB_GAME_DIR="$(realpath "$_bb_cur/$_name")"
                break 2
            fi
        done
        for _sub in "$_bb_cur"/*; do
            [[ -d "$_sub" ]] || continue
            _bn="$(basename -- "$_sub")"
            case "$_bn" in
                .*|out|bin|logs|user|patches|scripts|gpu|mods|launcher|launcher_v2|data|fsr4_shaders|licenses|server|online|tools|dantelion_gx|third_party|build_gpu|build_win32_gpu) continue ;;
            esac
            if [[ -f "$_sub/eboot.bin" ]]; then
                export BB_GAME_DIR="$(realpath "$_sub")"
                break 2
            fi
            for _name in CUSA03173 CUSA00900 CUSA00207 CUSA01363 game; do
                if [[ -f "$_sub/$_name/eboot.bin" ]]; then
                    export BB_GAME_DIR="$(realpath "$_sub/$_name")"
                    break 3
                fi
            done
        done
        _bb_next="$(dirname -- "$_bb_cur")"
        [[ "$_bb_next" == "$_bb_cur" ]] && break
        _bb_cur="$_bb_next"
    done
fi
if [[ -z ${BB_GAME_DIR:-} && -n ${DISPLAY:-}${WAYLAND_DISPLAY:-} && -x ./out/bb-launcher ]]; then
    _picked="$(./out/bb-launcher --pick-game-dir 2>/dev/null || true)"
    if [[ -n "$_picked" && -f "$_picked/eboot.bin" ]]; then
        export BB_GAME_DIR="$_picked"
    fi
fi

if [[ -z ${BB_MODS_DIR:-} ]]; then
    _saved_mods_dir="$(ini_val mods_dir "")"
    if [[ -n "$_saved_mods_dir" && -d "$_saved_mods_dir" ]]; then
        export BB_MODS_DIR="$_saved_mods_dir"
    fi
fi

export BB_SAVE_LOG="${BB_SAVE_LOG:-1}"
export BB_GX_MODULES="${BB_GX_MODULES:-all}"
export BB_FPS="${BB_FPS:-uncap}"
export BB_FPS_LIMIT="${BB_FPS_LIMIT:-0}"
export BB_PC_MODEL="${BB_PC_MODEL:-0}"
export BB_PREUPLOAD="${BB_PREUPLOAD:-2}"
export BB_READBACKS="${BB_READBACKS:-1}"
export BB_BREADCRUMBS="${BB_BREADCRUMBS:-0}"
export BB_INDIRECT_GUARD="${BB_INDIRECT_GUARD:-0}"
export BB_LIVE_RES="${BB_LIVE_RES:-0}"
export BB_WINDOW_MODE="${BB_WINDOW_MODE:-$(ini_val window_mode "")}"
export BB_FULLSCREEN="${BB_FULLSCREEN:-$(ini_val fullscreen 1)}"
export BB_PRESENT_MODE="${BB_PRESENT_MODE:-$(ini_val present_mode Mailbox)}"
# Map launcher online_pool from bbport.ini unless caller explicitly set BB_ONLINE in env.
if [[ -z ${BB_ONLINE:-} ]]; then
    _online_pool="$(ini_val online_pool "offline")"
    case "$_online_pool" in
        local_chalice)
            export BB_ONLINE=1
            export BB_NET_BACKEND=local_chalice
            unset BB_BBSC
            ;;
        yharnam_together|seamless)
            export BB_ONLINE=1
            export BB_NET_BACKEND=yharnam_together
            unset BB_BBSC
            ;;
        dream|huntersdream)
            export BB_ONLINE=1
            export BB_NET_BACKEND=thd
            _thd_id="$(ini_val thd_online_id "")"
            _thd_tok="$(ini_val thd_token "")"
            _thd_srv="$(ini_val thd_server "")"
            [[ -n "$_thd_id"  && -z ${BB_THD_ONLINE_ID:-}    ]] && export BB_THD_ONLINE_ID="$_thd_id"
            [[ -n "$_thd_tok" && -z ${BB_THD_TOKEN:-}        ]] && export BB_THD_TOKEN="$_thd_tok"
            [[ -n "$_thd_srv" && -z ${BB_COMMUNITY_SERVER:-} ]] && export BB_COMMUNITY_SERVER="$_thd_srv"
            unset BB_BBSC
            ;;
        *)
            ;;
    esac
fi
export BB_SKIP_NETWORK_CHOICE="${BB_SKIP_NETWORK_CHOICE:-$(ini_val skip_network_choice 1)}"
if [[ -z ${BB_LANGUAGE:-} ]]; then
    _gtl="$(ini_val game_text_language auto)"
    if [[ -z "$_gtl" || "$_gtl" == "auto" ]]; then
        _ll="$(ini_val launcher_lang "")"
        case "$_ll" in
            en) _gtl=enus ;; ru) _gtl=ruru ;; de) _gtl=dede ;; fr) _gtl=frfr ;;
            es) _gtl=eses ;; it) _gtl=itit ;; pt-BR|pt-br) _gtl=ptbr ;; pt-PT|pt-pt) _gtl=ptpt ;;
            pl) _gtl=plpl ;; tr) _gtl=trtr ;; ja) _gtl=jajp ;; ko) _gtl=kokr ;;
            zh-CN|zh-cn) _gtl=zhcn ;; zh-TW|zh-tw) _gtl=zhtw ;;
        esac
    fi
    case "$_gtl" in
        jajp) _bb_lang=0 ;;  enus) _bb_lang=1 ;;  frfr) _bb_lang=2 ;;  eses) _bb_lang=3 ;;
        dede) _bb_lang=4 ;;  itit) _bb_lang=5 ;;  nlnl) _bb_lang=6 ;;  ptpt) _bb_lang=7 ;;
        ruru) _bb_lang=8 ;;  kokr) _bb_lang=9 ;;  zhtw) _bb_lang=10 ;; zhcn) _bb_lang=11 ;;
        fifi) _bb_lang=12 ;; svse) _bb_lang=13 ;; dadk) _bb_lang=14 ;; nono) _bb_lang=15 ;;
        plpl) _bb_lang=16 ;; ptbr) _bb_lang=17 ;; engb) _bb_lang=18 ;; trtr) _bb_lang=19 ;;
        esar) _bb_lang=20 ;;
        *)    _bb_lang="$(ini_val language 1)" ;;
    esac
    export BB_LANGUAGE="$_bb_lang"
fi

if [[ -f ./scripts/run.sh ]]; then
    exec bash ./scripts/run.sh "${_bb_fwd_args[@]}"
fi
exec bash ./run.sh "${_bb_fwd_args[@]}"
