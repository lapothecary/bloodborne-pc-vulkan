#!/usr/bin/env python3
"""Bundle portable Linux shared libraries into out/gpu/ and enforce ISA / TLS gates.

Guarantees that prebuilt Linux releases:
  1. Have ZERO x86-64-v4 (AVX-512) GNU property requirements in any executable or .so.
  2. Have ZERO AVX-512 (zmm) instructions in our compiled binaries (works on Ryzen 1000-5000,
     Intel Haswell-14th gen / Core Ultra, Steam Deck, etc.).
  3. Keep libbbgpu.so PT_TLS <= 0x124e8 so PS4 guest TLS fits safely.
  4. Bundle distro-varying shared libs (libSDL3, libfmt, libSPIRV-Tools, libxxhash, FFmpeg,
     protobuf/absl, miniupnpc) into out/gpu/ with $ORIGIN RPATH so the archive runs across
     Ubuntu, CachyOS, Arch, Fedora, Bazzite, and SteamOS without SONAME mismatches.
"""
from __future__ import annotations

import os
import re
import shutil
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
OUT = ROOT / "out"
GPU_DIR = OUT / "gpu"
SERVER_DIR = OUT / "server"
SERVER_LIB_DIR = SERVER_DIR / "lib"

# Core OS, glibc, C++ runtime, graphics driver, display server, and audio server libraries
# that MUST ALWAYS come from the host OS (never bundle these!).
SYSTEM_LIB_PREFIXES = (
    "linux-vdso",
    "ld-linux",
    "libc.so",
    "libm.so",
    "libmvec.so",
    "libpthread.so",
    "libdl.so",
    "librt.so",
    "libresolv.so",
    "libanl.so",
    "libutil.so",
    "libnsl.so",
    "libnss_",
    "libgcc_s.so",
    "libstdc++.so",
    "libgomp.so",
    "libatomic.so",
    "libz.so.1",
    "libvulkan.so",
    "libGL",
    "libEGL",
    "libGLES",
    "libdrm",
    "libgbm.so",
    "libX11",
    "libXext",
    "libXrender",
    "libXfixes",
    "libXcursor",
    "libXi",
    "libXrandr",
    "libXss",
    "libXau",
    "libXdmcp",
    "libXdamage",
    "libXcomposite",
    "libXxf86vm",
    "libxcb",
    "libxkbcommon",
    "libwayland",
    "libasound.so",
    "libpulse",
    "libpipewire",
    "libjack",
    "libsndio",
    "libdbus",
    "libglib-",
    "libgobject-",
    "libgio-",
    "libgmodule-",
    "libgthread-",
    "libgtk-",
    "libgdk",
    "libatk",
    "libpango",
    "libcairo",
    "libharfbuzz",
    "libfreetype",
    "libfontconfig",
    "libfribidi",
    "libthai",
    "libpixman",
    "libwebkit",
    "libjavascriptcore",
    "libsoup",
    "libexpat",
    "libffi",
    "libpcre.so",
    "libpcre2-8",
    "libmount",
    "libblkid",
    "libselinux",
    "libsepol",
    "libsystemd",
    "libudev",
    "libcap.so",
    "libseccomp",
    "libaudit",
    "libpam",
    "libssl.so",
    "libcrypto.so",
    "libp11-kit",
    "libgpg-error",
    "libgcrypt",
    "libkrb5",
    "libk5crypto",
    "libgssapi",
    "libcom_err",
    "libkeyutils",
    "libOpenCL",
    "libva.so",
    "libva-drm",
    "libva-x11",
    "libvdpau",
    "libnvidia",
    "libcuda",
    "libbbgpu.so",
    "libbbnet20.so",
    "libbbcoop.so",
    "libbbport_dlss.so",
)


def is_system_lib(soname: str) -> bool:
    return any(soname.startswith(p) for p in SYSTEM_LIB_PREFIXES)


def run(cmd: list[str], check: bool = True) -> subprocess.CompletedProcess[str]:
    return subprocess.run(cmd, check=check, text=True, capture_output=True)


def parse_ldd(path: Path) -> list[tuple[str, Path]]:
    res = run(["ldd", str(path)], check=False)
    out: list[tuple[str, Path]] = []
    for line in res.stdout.splitlines():
        m = re.match(r"^\s*(\S+)\s*=>\s*(\S+)\s*\(", line)
        if not m:
            continue
        soname, resolved = m.group(1), m.group(2)
        if resolved == "not" or not os.path.isfile(resolved):
            continue
        out.append((soname, Path(resolved)))
    return out


def bundle_deps(targets: list[Path], dest_dir: Path = GPU_DIR) -> list[Path]:
    dest_dir.mkdir(parents=True, exist_ok=True)
    queue: list[Path] = [t for t in targets if t.is_file()]
    visited: set[Path] = set()
    bundled: dict[str, Path] = {}

    while queue:
        cur = queue.pop(0)
        real_cur = cur.resolve()
        if real_cur in visited:
            continue
        visited.add(real_cur)
        for soname, resolved in parse_ldd(cur):
            if is_system_lib(soname):
                continue
            dst = dest_dir / soname
            if soname not in bundled:
                if resolved.resolve() != dst.resolve():
                    shutil.copy2(resolved, dst)
                    os.chmod(dst, 0o755)
                bundled[soname] = dst
                queue.append(dst)

    print(f"[bundle_linux_deps] Bundled {len(bundled)} shared libraries into {dest_dir}")
    for name in sorted(bundled):
        print(f"  + {name}")
    return list(bundled.values())


def find_qt6_sqlite_plugin() -> Path | None:
    plugin_roots: list[Path] = []
    for tool, args in (("qtpaths6", ["--query", "QT_INSTALL_PLUGINS"]),
                       ("qmake6", ["-query", "QT_INSTALL_PLUGINS"])):
        if shutil.which(tool):
            res = run([tool, *args], check=False)
            p = res.stdout.strip()
            if p:
                plugin_roots.append(Path(p))
    plugin_roots.extend([
        Path("/usr/lib/x86_64-linux-gnu/qt6/plugins"),
        Path("/usr/lib/qt6/plugins"),
        Path("/usr/lib64/qt6/plugins"),
    ])
    for root in plugin_roots:
        cand = root / "sqldrivers" / "libqsqlite.so"
        if cand.is_file():
            return cand
    return None


def bundle_server_deps() -> tuple[list[Path], list[Path]]:
    server_bin = SERVER_DIR / "bb-coop-server"
    if not server_bin.is_file():
        return [], []
    targets = [server_bin]
    plugins: list[Path] = []
    qsqlite = find_qt6_sqlite_plugin()
    if qsqlite is not None:
        dst_dir = SERVER_DIR / "sqldrivers"
        dst_dir.mkdir(parents=True, exist_ok=True)
        dst_plugin = dst_dir / "libqsqlite.so"
        shutil.copy2(qsqlite, dst_plugin)
        os.chmod(dst_plugin, 0o755)
        targets.append(dst_plugin)
        plugins.append(dst_plugin)
        print(f"[bundle_linux_deps] Bundled Qt6 SQLite plugin: {dst_plugin}")
    else:
        print("[bundle_linux_deps] WARNING: Qt6 libqsqlite.so not found", file=sys.stderr)
    (SERVER_DIR / "qt.conf").write_text("[Paths]\nPlugins = .\n", encoding="utf-8")
    srv_libs = bundle_deps(targets, dest_dir=SERVER_LIB_DIR)
    if shutil.which("patchelf"):
        run(["patchelf", "--force-rpath", "--set-rpath", "$ORIGIN/lib:$ORIGIN", str(server_bin)])
        for lib in srv_libs:
            if lib.is_file():
                run(["patchelf", "--force-rpath", "--set-rpath", "$ORIGIN", str(lib)])
        for plg in plugins:
            if plg.is_file():
                run(["patchelf", "--force-rpath", "--set-rpath", "$ORIGIN/../lib:$ORIGIN", str(plg)])
    return [server_bin], srv_libs + plugins


def patch_rpaths(executables: list[Path], libs: list[Path]) -> None:
    if not shutil.which("patchelf"):
        print("[bundle_linux_deps] WARNING: patchelf not found, skipping RPATH patching")
        return
    for exe in executables:
        if exe.is_file():
            run(["patchelf", "--force-rpath", "--set-rpath", "$ORIGIN/gpu:$ORIGIN", str(exe)])
    for lib in libs:
        if lib.is_file():
            run(["patchelf", "--force-rpath", "--set-rpath", "$ORIGIN", str(lib)])


def verify_isa_and_tls(own_binaries: list[Path], all_check_files: list[Path]) -> None:
    errors: list[str] = []

    # 1. Check GNU_PROPERTY_X86_ISA_1_NEEDED across every binary and bundled library.
    for f in all_check_files:
        if not f.is_file():
            continue
        res = run(["readelf", "-n", str(f)], check=False)
        for line in res.stdout.splitlines():
            if "x86 ISA needed:" in line and "x86-64-v4" in line:
                errors.append(f"FORBIDDEN x86-64-v4 ISA needed in {f}: {line.strip()}")

    # 2. Check our own compiled binaries for any AVX-512 (zmm) instructions.
    for f in own_binaries:
        if not f.is_file():
            continue
        res = run(["objdump", "-d", str(f)], check=False)
        for line in res.stdout.splitlines():
            if re.search(r"%zmm\d+", line):
                errors.append(f"FORBIDDEN AVX-512 zmm instruction in {f}: {line.strip()}")
                break

    # 3. Check PT_TLS <= 0x124e8 on out/gpu/libbbgpu.so.
    bbgpu = GPU_DIR / "libbbgpu.so"
    if bbgpu.is_file():
        res = run(["readelf", "-lW", str(bbgpu)], check=False)
        for line in res.stdout.splitlines():
            parts = line.split()
            if parts and parts[0] == "TLS" and len(parts) >= 6:
                memsz = int(parts[5], 16)
                print(f"[bundle_linux_deps] libbbgpu.so PT_TLS = {memsz:#x} (limit 0x124e8)")
                if memsz > 0x124E8:
                    errors.append(f"libbbgpu.so PT_TLS {memsz:#x} exceeds safe limit 0x124e8!")

    if errors:
        print("[bundle_linux_deps] VERIFICATION FAILED:", file=sys.stderr)
        for e in errors:
            print(f"  ERROR: {e}", file=sys.stderr)
        sys.exit(1)
    print("[bundle_linux_deps] ISA & TLS verification PASSED (0 x86-64-v4, 0 zmm, PT_TLS OK)")


def main() -> None:
    own_exes = [OUT / "bb-vulkan", OUT / "bb-gpu-capabilities"]
    own_libs = [GPU_DIR / "libbbgpu.so", GPU_DIR / "libbbnet20.so", GPU_DIR / "libbbcoop.so"]
    launcher = OUT / "bb-launcher"

    bundled_libs = bundle_deps(own_exes + [l for l in own_libs if l.is_file()])
    patch_rpaths(own_exes, [l for l in own_libs if l.is_file()] + bundled_libs)

    srv_exes, srv_extra = bundle_server_deps()

    own_all = [p for p in own_exes + [launcher] + own_libs + srv_exes if p.is_file()]
    verify_isa_and_tls(own_all, own_all + bundled_libs + srv_extra)


if __name__ == "__main__":
    main()
