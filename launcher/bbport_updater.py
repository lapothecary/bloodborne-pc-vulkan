#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""One-click GitHub Release self-updater for Bloodborne PC Vulkan (Windows & Linux).

Verifies updates cryptographically by SHA-256 (both per-binary core file hashes and full
archive SHA-256), so both new tags (v1.1.6+) and hotfix rebuilds under the same tag (v1.1.5)
are detected accurately without re-downloading when already up to date.

User data (`user/savedata`, `bbport.ini`, `launcher-win.json`, `mods/`, `mods.json`,
`patches.json`, `logs/`, and `CUSA*` game folders) is strictly preserved.
"""

from __future__ import annotations

import base64
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import stat
import subprocess
import sys
import tarfile
import time
import urllib.error
import urllib.parse
import urllib.request
import xml.etree.ElementTree as ET
import zipfile

GITHUB_REPO = "lapothecary/bloodborne-pc-vulkan"
USER_AGENT = "BloodbornePCVulkan-Updater/1.3.0"
VERSION_STATE_FILE = ".bbport-version.json"

LINUX_ARCHIVE = "bloodborne-pc-vulkan-linux-x86_64-prebuilt.tar.gz"
LINUX_MANIFEST = "linux-manifest.json"
WINDOWS_ARCHIVE = "bloodborne-pc-vulkan-windows-x86_64-prebuilt.zip"
WINDOWS_MANIFEST = "windows-manifest.json"

LINUX_CORE_FILES = (
    "out/gpu/libbbgpu.so",
    "out/gpu/libbbcoop.so",
    "out/gpu/libbbnet20.so",
    "out/bb-vulkan",
    "out/bb-launcher",
    "launcher/bbport_updater.py",
    "launcher/ui/app.js",
    "data/shader_recipes.bbrc",
)
WINDOWS_CORE_FILES = (
    "bin/Bloodborne.exe",
    "Bloodborne.exe",
    "online/bbcoop.dll",
    "online/bbnet20.dll",
    "Launcher.exe",
    "launcher/bbport_updater.py",
    "launcher/ui/app.js",
    "data/shader_recipes.bbrc",
)

PROTECTED_NAMES = {
    "user",
    "mods",
    "logs",
    "bbport.ini",
    "launcher-win.json",
    "mods.json",
    "patches.json",
    ".update_tmp",
}

# Obsolete files removed from non-git release installs during 1-click self-updates
# (only removed when absent from the incoming staged package).
WINDOWS_OBSOLETE_FILES = (
    "play.bat",
    "run.py",
    "LICENSE",
    "NVIDIA-DLSS-LICENSE.txt",
    "README-Windows.txt",
    "scripts/env_vars.py",
    "scripts/launch_prep.py",
    "launcher/bloodborne.ico",
)
LINUX_OBSOLETE_FILES = (
    "run.sh",
    "run.py",
    "scripts/package_release.sh",
    "scripts/diagnose_boot.gdb",
    "scripts/env_vars.py",
    "launcher/bloodborne.ico",
)
# Obsolete directories (dir_rel, required_replacement_rel) removed from non-git release installs
# strictly when absent from the incoming staged package AND the replacement path is present.
OBSOLETE_DIRS = (
    ("launcher_v2", "launcher/ui/index.html"),
    ("tools", "scripts/party_boss_events.py"),
    ("fsr4_shaders", "data/fsr4_shaders"),
    ("licenses", "data/licenses"),
)


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    try:
        with path.open("rb") as f:
            while True:
                chunk = f.read(256 * 1024)
                if not chunk:
                    break
                h.update(chunk)
        return h.hexdigest().lower()
    except OSError:
        return ""


def _http_get_bytes(url: str, timeout: float = 12.0, accept: str = "*/*") -> bytes:
    req = urllib.request.Request(
        url,
        headers={
            "User-Agent": USER_AGENT,
            "Accept": accept,
            "Cache-Control": "no-cache, no-store, max-age=0",
            "Pragma": "no-cache",
        },
    )
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return resp.read()


def read_local_state(port_dir: Path) -> dict:
    p = Path(port_dir) / VERSION_STATE_FILE
    try:
        if p.is_file():
            data = json.loads(p.read_text(encoding="utf-8"))
            if isinstance(data, dict):
                return data
    except (OSError, ValueError):
        pass
    return {}


def local_core_fingerprint(port_dir: Path, is_windows: bool | None = None) -> str:
    if is_windows is None:
        is_windows = sys.platform == "win32"
    port_dir = Path(port_dir)
    if is_windows:
        primary = port_dir / "bin/Bloodborne.exe"
        if not primary.is_file():
            primary = port_dir / "bin/bb-probe.exe"
    else:
        primary = port_dir / "out/gpu/libbbgpu.so"
    digest = sha256_file(primary)
    return digest[:12] if digest else "unknown"


def _parse_sha256_text(text: str) -> str:
    for line in text.splitlines():
        parts = line.strip().split()
        if parts and len(parts[0]) == 64 and all(c in "0123456789abcdefABCDEF" for c in parts[0]):
            return parts[0].lower()
    return ""


def is_managed_by_recomplauncher() -> bool:
    """True when launched by RecompLauncher (self-update must stay disabled)."""
    return os.environ.get("RECOMPLAUNCHER", "").strip() == "1"


def is_prerelease_tag(tag: str) -> bool:
    t = (tag or "").strip().lower()
    return ("-beta" in t) or ("-rc" in t) or ("-alpha" in t)


def _read_ini_update_channel(port_dir: Path) -> str:
    ini_path = Path(port_dir) / "bbport.ini"
    try:
        if not ini_path.is_file():
            return ""
        for raw_line in ini_path.read_text(encoding="utf-8", errors="replace").splitlines():
            line = raw_line.strip()
            if not line or line.startswith("#") or line.startswith(";") or "=" not in line:
                continue
            k, v = line.split("=", 1)
            if k.strip().lower() == "update_channel":
                val = v.strip().lower()
                if val in ("stable", "beta"):
                    return val
    except OSError:
        pass
    return ""


def resolve_update_channel(port_dir: Path, explicit_channel: str | None = None) -> str:
    """Resolves active update channel ('stable' or 'beta').

    Priority: explicit CLI/arg override -> `update_channel` in `bbport.ini` -> auto-detect from
    `.bbport-version.json` (`-beta`/`-rc`/`-alpha` installs track Beta automatically; stable
    installs stay on Stable unless opted in).
    """
    ch = (explicit_channel or "").strip().lower()
    if ch in ("stable", "beta"):
        return ch
    ini_ch = _read_ini_update_channel(port_dir)
    if ini_ch in ("stable", "beta"):
        return ini_ch
    local_tag = str(read_local_state(port_dir).get("tag") or "").strip()
    return "beta" if is_prerelease_tag(local_tag) else "stable"


_SEMVER_RE = re.compile(r"^v?(\d+)\.(\d+)\.(\d+)(?:[-+].*)?$", re.IGNORECASE)


def _release_sort_key(tag: str, is_prerelease: bool, published_at: str) -> tuple:
    """Semver-aware ordering so v1.3.8-beta > v1.3.7, v1.3.8 > v1.3.8-beta, v1.3.9-beta > v1.3.8."""
    m = _SEMVER_RE.match((tag or "").strip())
    if m:
        ver = (int(m.group(1)), int(m.group(2)), int(m.group(3)))
    else:
        ver = (0, 0, 0)
    stability = 0 if (is_prerelease or is_prerelease_tag(tag)) else 1
    return (ver[0], ver[1], ver[2], stability, published_at or "")


def _discover_beta_tags_from_atom(bust: str = "") -> list[str]:
    """Discovers non-draft release tags (including pre-releases) via GitHub's Atom feed.

    Uses github.com/releases.atom instead of api.github.com so Beta checks never hit
    unauthenticated GitHub REST API rate limits (60 req/hr per IP).
    Returns tags sorted newest-first by `_release_sort_key`.
    """
    raw = _http_get_bytes(
        f"https://github.com/{GITHUB_REPO}/releases.atom{bust}",
        timeout=10.0,
        accept="application/atom+xml, application/xml, text/xml, */*",
    )
    root = ET.fromstring(raw)
    ns = {"a": "http://www.w3.org/2005/Atom"}
    seen: set[str] = set()
    candidates: list[tuple[tuple, str]] = []
    for entry in root.findall("a:entry", ns):
        href = ""
        link = entry.find("a:link", ns)
        if link is not None:
            href = str(link.attrib.get("href") or "")
        if "/releases/tag/" not in href:
            continue
        raw_tag = href.rsplit("/releases/tag/", 1)[-1].split("?", 1)[0].split("#", 1)[0]
        rtag = urllib.parse.unquote(raw_tag).strip()
        if not rtag or rtag in ("latest", "main", "master", "beta") or rtag in seen:
            continue
        seen.add(rtag)
        updated = (entry.findtext("a:updated", "", ns) or "").strip()
        candidates.append((_release_sort_key(rtag, is_prerelease_tag(rtag), updated), rtag))
    candidates.sort(key=lambda item: item[0], reverse=True)
    return [tag for _, tag in candidates]


def _select_beta_release(releases: list, archive_name: str, manifest_name: str) -> dict | None:
    """Selects the newest valid non-draft release (pre-release or newer stable) with platform assets."""
    candidates: list[tuple[tuple, dict]] = []
    for rel in releases:
        if not isinstance(rel, dict) or rel.get("draft"):
            continue
        rtag = str(rel.get("tag_name") or "").strip()
        if not rtag or rtag in ("latest", "main", "master", "beta"):
            continue
        assets = rel.get("assets") or []
        asset_names = {str(a.get("name") or "") for a in assets if isinstance(a, dict)}
        if manifest_name not in asset_names and archive_name not in asset_names:
            continue
        key = _release_sort_key(rtag, bool(rel.get("prerelease")), str(rel.get("published_at") or ""))
        candidates.append((key, rel))
    if not candidates:
        return None
    candidates.sort(key=lambda item: item[0], reverse=True)
    return candidates[0][1]


def check_for_update(
    port_dir: Path,
    is_windows: bool | None = None,
    channel: str | None = None,
) -> dict:
    """Checks GitHub Releases (`stable` or `beta`) and compares SHA-256 hashes against `port_dir`.

    Returns dict with keys:
      ok: bool
      up_to_date: bool
      channel: str ("stable" | "beta")
      prerelease: bool
      tag: str
      local_tag: str
      commit: str
      archive_name: str
      archive_url: str
      archive_sha256: str
      archive_size: int
      local_short_hash: str
      remote_short_hash: str
      published_at: str
      error: str (when ok is False)
    """
    if is_windows is None:
        is_windows = sys.platform == "win32"
    port_dir = Path(port_dir)
    eff_channel = resolve_update_channel(port_dir, channel)
    local_state = read_local_state(port_dir)
    local_fp = local_core_fingerprint(port_dir, is_windows)
    local_tag = str(local_state.get("tag") or "").strip()

    if is_managed_by_recomplauncher():
        eff_local_tag = local_tag or "latest"
        return {
            "ok": True,
            "up_to_date": True,
            "managed_by_recomplauncher": True,
            "channel": eff_channel,
            "prerelease": is_prerelease_tag(eff_local_tag),
            "tag": eff_local_tag,
            "local_tag": eff_local_tag,
            "commit": str(local_state.get("commit") or "")[:7],
            "archive_name": WINDOWS_ARCHIVE if is_windows else LINUX_ARCHIVE,
            "archive_url": "",
            "archive_sha256": str(local_state.get("archive_sha256") or ""),
            "archive_size": 0,
            "local_short_hash": local_fp,
            "remote_short_hash": local_fp,
            "published_at": str(local_state.get("published_at") or ""),
            "detail": "RecompLauncher keeps this up to date",
            "error": "",
        }
    archive_name = WINDOWS_ARCHIVE if is_windows else LINUX_ARCHIVE
    manifest_name = WINDOWS_MANIFEST if is_windows else LINUX_MANIFEST
    base_dl = f"https://github.com/{GITHUB_REPO}/releases/latest/download"
    bust = f"?_={int(time.time())}"

    manifest = {}
    beta_rel: dict | None = None
    beta_tag = ""

    if eff_channel == "beta":
        # Primary (zero API rate limit): discover release/pre-release tags via GitHub Atom feed
        # sorted by semver (`v1.3.9-beta > v1.3.8 > v1.3.8-beta > v1.3.7`) and fetch the live
        # platform manifest directly from GitHub CDN.
        candidate_tags: list[str] = []
        try:
            candidate_tags = _discover_beta_tags_from_atom(bust)[:6]
        except Exception:
            candidate_tags = []

        # Secondary fallback: GitHub REST API (used only if Atom feed failed).
        if not candidate_tags:
            try:
                api_raw = _http_get_bytes(
                    f"https://api.github.com/repos/{GITHUB_REPO}/releases?per_page=15",
                    timeout=10.0,
                    accept="application/vnd.github+json",
                )
                parsed_rels = json.loads(api_raw.decode("utf-8", errors="replace"))
                if isinstance(parsed_rels, list):
                    beta_rel = _select_beta_release(parsed_rels, archive_name, manifest_name)
                    if beta_rel:
                        api_beta_tag = str(beta_rel.get("tag_name") or "").strip()
                        if api_beta_tag:
                            candidate_tags.append(api_beta_tag)
            except Exception:
                beta_rel = None

        # Tertiary CDN fallback: probe currently installed prerelease tag, then /releases/latest.
        if is_prerelease_tag(local_tag) and local_tag not in candidate_tags:
            candidate_tags.append(local_tag)

        dl_bases: list[tuple[str, str]] = [
            (t, f"https://github.com/{GITHUB_REPO}/releases/download/{t}") for t in candidate_tags
        ]
        dl_bases.append(("", base_dl))
        for cand_tag, cand_dl in dl_bases:
            try:
                raw_m = _http_get_bytes(f"{cand_dl}/{manifest_name}{bust}", timeout=10.0)
                parsed = json.loads(raw_m.decode("utf-8", errors="replace"))
                if isinstance(parsed, dict) and parsed:
                    manifest = parsed
                    beta_tag = str(parsed.get("tag") or cand_tag or "").strip()
                    break
            except Exception:
                continue
    else:
        try:
            raw_m = _http_get_bytes(f"{base_dl}/{manifest_name}{bust}", timeout=10.0)
            parsed = json.loads(raw_m.decode("utf-8", errors="replace"))
            if isinstance(parsed, dict):
                manifest = parsed
        except Exception:
            manifest = {}

    tag = str(manifest.get("tag") or beta_tag or "").strip()
    commit = str(manifest.get("commit") or "")
    archive_sha256 = str(manifest.get("archive_sha256") or "").lower()
    archive_size = int(manifest.get("archive_size") or 0)
    # Pin download URL to the exact tag from the manifest so a floating /releases/latest/
    # redirect can never mix an older manifest's SHA-256 with a newer tag's archive.
    # Guard against branch names (`main`, `master`, `beta`) ever leaking from CI workflow_dispatch.
    if tag and tag not in ("latest", "main", "master", "beta"):
        tag_dl = f"https://github.com/{GITHUB_REPO}/releases/download/{tag}"
    else:
        if tag in ("main", "master", "beta"):
            tag = ""
        tag_dl = base_dl
    archive_url = f"{tag_dl}/{archive_name}"
    published_at = str(manifest.get("published_at") or "")
    remote_core: dict[str, str] = {}
    if isinstance(manifest.get("core_files"), dict):
        remote_core = {str(k): str(v).lower() for k, v in manifest["core_files"].items() if v}

    # Enrich from already-fetched beta release metadata if manifest lacked size/sha/published_at.
    if beta_rel and (not archive_sha256 or archive_size <= 0 or not published_at):
        published_at = published_at or str(beta_rel.get("published_at") or "")
        for asset in beta_rel.get("assets") or []:
            if asset.get("name") == archive_name:
                archive_url = str(asset.get("browser_download_url") or archive_url)
                archive_size = archive_size or int(asset.get("size") or 0)
                digest = str(asset.get("digest") or "")
                if not archive_sha256 and digest.startswith("sha256:"):
                    archive_sha256 = digest.split(":", 1)[1].strip().lower()

    # Fallback / enrichment via .sha256 sidecar or GitHub REST API if manifest was absent.
    if not archive_sha256:
        try:
            sha_url = f"{tag_dl}/{archive_name}.sha256"
            if tag_dl == base_dl or eff_channel == "beta":
                sha_url += bust
            sha_txt = _http_get_bytes(sha_url, timeout=10.0).decode(
                "utf-8", errors="replace"
            )
            archive_sha256 = _parse_sha256_text(sha_txt)
        except Exception:
            pass

    if (not tag or not archive_sha256 or archive_size <= 0) and eff_channel != "beta":
        try:
            api_raw = _http_get_bytes(
                f"https://api.github.com/repos/{GITHUB_REPO}/releases/latest",
                timeout=10.0,
                accept="application/vnd.github+json",
            )
            rel = json.loads(api_raw.decode("utf-8", errors="replace"))
            api_tag = str(rel.get("tag_name") or "").strip()
            if not tag and api_tag:
                tag = api_tag
                archive_url = f"https://github.com/{GITHUB_REPO}/releases/download/{tag}/{archive_name}"
            published_at = published_at or str(rel.get("published_at") or "")
            for asset in rel.get("assets") or []:
                if asset.get("name") == archive_name:
                    if not tag or tag == api_tag:
                        archive_url = str(asset.get("browser_download_url") or archive_url)
                    archive_size = archive_size or int(asset.get("size") or 0)
                    digest = str(asset.get("digest") or "")
                    if not archive_sha256 and digest.startswith("sha256:"):
                        archive_sha256 = digest.split(":", 1)[1].strip().lower()
        except urllib.error.URLError as exc:
            if not archive_sha256:
                other_manifest = LINUX_MANIFEST if is_windows else WINDOWS_MANIFEST
                try:
                    other_raw = _http_get_bytes(f"{base_dl}/{other_manifest}{bust}", timeout=6.0)
                    if json.loads(other_raw.decode("utf-8", errors="replace")).get("tag"):
                        plat = "Windows" if is_windows else "Linux"
                        return {
                            "ok": False,
                            "up_to_date": False,
                            "channel": eff_channel,
                            "local_tag": local_tag,
                            "local_short_hash": local_fp,
                            "error": f"{plat} release build is still uploading on GitHub — retry in a few minutes.",
                        }
                except Exception:
                    pass
                return {
                    "ok": False,
                    "up_to_date": False,
                    "channel": eff_channel,
                    "local_tag": local_tag,
                    "local_short_hash": local_fp,
                    "error": f"Network error: {exc.reason if hasattr(exc, 'reason') else exc}",
                }
        except Exception as exc:
            if not archive_sha256:
                return {
                    "ok": False,
                    "up_to_date": False,
                    "channel": eff_channel,
                    "local_tag": local_tag,
                    "local_short_hash": local_fp,
                    "error": str(exc),
                }

    if not archive_sha256:
        return {
            "ok": False,
            "up_to_date": False,
            "channel": eff_channel,
            "local_tag": local_tag,
            "local_short_hash": local_fp,
            "error": f"Release asset {archive_name} (or its SHA-256) was not found on GitHub.",
        }

    # Determine whether local files already match the remote build 1:1.
    core_matches = False
    if remote_core:
        core_matches = True
        for rel_path, expected_hash in remote_core.items():
            actual_hash = sha256_file(port_dir / rel_path)
            if not actual_hash or actual_hash != expected_hash:
                core_matches = False
                break

    recorded_archive_sha = str(local_state.get("archive_sha256") or "").lower()
    if remote_core:
        # Both freshly unpacked archives and updater-installed copies have matching core_files!
        up_to_date = core_matches and (not recorded_archive_sha or recorded_archive_sha == archive_sha256)
    else:
        up_to_date = bool(recorded_archive_sha and recorded_archive_sha == archive_sha256)

    primary_key = "bin/Bloodborne.exe" if is_windows else "out/gpu/libbbgpu.so"
    remote_fp = (remote_core.get(primary_key) or remote_core.get("bin/bb-probe.exe") or archive_sha256)[:12]
    eff_tag = tag or "latest"

    return {
        "ok": True,
        "up_to_date": up_to_date,
        "channel": eff_channel,
        "prerelease": bool(beta_rel.get("prerelease")) if beta_rel else is_prerelease_tag(eff_tag),
        "tag": eff_tag,
        "local_tag": local_tag or eff_tag,
        "commit": commit[:7] if commit else "",
        "archive_name": archive_name,
        "archive_url": archive_url,
        "archive_sha256": archive_sha256,
        "archive_size": archive_size,
        "core_files": remote_core,
        "local_short_hash": local_fp,
        "remote_short_hash": remote_fp,
        "published_at": published_at,
        "error": "",
    }


def _safe_extract_zip(archive_path: Path, dest_dir: Path) -> None:
    dest_resolved = dest_dir.resolve()
    with zipfile.ZipFile(archive_path, "r") as zf:
        for member in zf.infolist():
            target = (dest_dir / member.filename).resolve()
            if target != dest_resolved and dest_resolved not in target.parents:
                raise RuntimeError(f"Unsafe path in zip archive: {member.filename}")
        zf.extractall(dest_dir)


def _safe_extract_tar(archive_path: Path, dest_dir: Path) -> None:
    dest_resolved = dest_dir.resolve()
    with tarfile.open(archive_path, "r:*") as tf:
        for member in tf.getmembers():
            target = (dest_dir / member.name).resolve()
            if target != dest_resolved and dest_resolved not in target.parents:
                raise RuntimeError(f"Unsafe path in tar archive: {member.name}")
            if member.issym() or member.islnk():
                link_target = (target.parent / member.linkname).resolve()
                if link_target != dest_resolved and dest_resolved not in link_target.parents:
                    raise RuntimeError(f"Unsafe symlink in tar archive: {member.name}")
        try:
            tf.extractall(dest_dir, filter="tar")
        except TypeError:
            tf.extractall(dest_dir)


def _ps_quote(value: str) -> str:
    """Single-quote a string safely for PowerShell (handles Cyrillic, spaces, $, %, & and ')."""
    return "'" + value.replace("'", "''") + "'"


def _build_windows_apply_ps_script(
    staged: Path,
    port_dir: Path,
    tmp_root: Path,
    relaunch_exe: Path,
    relaunch_args: list[str],
    wait_pids: list[int],
    obsolete_files: list[str] | None = None,
    obsolete_dirs: list[tuple[str, str]] | None = None,
) -> tuple[str, str]:
    """Builds a UTF-16LE base64 PowerShell updater script that never uses cmd.exe/tasklist/find.

    - Immune to Cyrillic paths (`Загрузки`), spaces, and OEM CP866 codepage corruption.
    - Runs strictly from RAM (`-EncodedCommand`), so `.update_tmp` has zero open handles and
      is deleted cleanly every time.
    - Waits cleanly for both child Python PID and PyInstaller parent bootloader PID.
    - Clears `_MEIPASS2` before relaunching `Launcher.exe` so PyInstaller starts fresh.
    """
    staged_s = str(staged).rstrip("\\/")
    port_s = str(port_dir).rstrip("\\/")
    tmp_s = str(tmp_root).rstrip("\\/")
    patches_s = str(port_dir / "out" / "patches.bin")
    launch_env_s = str(port_dir / "out" / "launch_env.txt")
    log_s = str(port_dir / "logs" / "updater.log")
    exe_s = str(relaunch_exe)
    pids_literal = ", ".join(str(int(p)) for p in wait_pids if int(p) > 0)
    args_literal = ", ".join(_ps_quote(a) for a in relaunch_args)
    obs_literal = ", ".join(_ps_quote(rel.replace("/", "\\")) for rel in (obsolete_files or []))
    obs_dirs_literal = ", ".join(
        f"@({_ps_quote(d.replace('/', chr(92)))}, {_ps_quote(rep.replace('/', chr(92)))})"
        for d, rep in (obsolete_dirs or [])
    )

    ps_script = (
        "$ErrorActionPreference = 'Continue'\n"
        f"$staged = {_ps_quote(staged_s)}\n"
        f"$portDir = {_ps_quote(port_s)}\n"
        f"$tmpRoot = {_ps_quote(tmp_s)}\n"
        f"$patchesBin = {_ps_quote(patches_s)}\n"
        f"$launchEnvTxt = {_ps_quote(launch_env_s)}\n"
        f"$logPath = {_ps_quote(log_s)}\n"
        f"$relaunchExe = {_ps_quote(exe_s)}\n"
        f"$relaunchArgs = @({args_literal})\n"
        f"$waitPids = @({pids_literal})\n"
        f"$obsoleteFiles = @({obs_literal})\n"
        f"$obsoleteDirs = @({obs_dirs_literal})\n"
        "function Write-UpdLog([string]$msg) {\n"
        "    try {\n"
        "        $up = $env:USERPROFILE\n"
        "        if ($up -and $msg) { $msg = $msg -ireplace [regex]::Escape($up), '%USERPROFILE%' }\n"
        "        $ld = Split-Path -Parent $logPath\n"
        "        if ($ld -and -not (Test-Path -LiteralPath $ld)) { [void][System.IO.Directory]::CreateDirectory($ld) }\n"
        "        Add-Content -LiteralPath $logPath -Value ('[' + (Get-Date -Format 'yyyy-MM-dd HH:mm:ss') + '] ' + $msg) -Encoding UTF8\n"
        "    } catch {}\n"
        "}\n"
        "Write-UpdLog ('Updater started; waiting for PIDs: ' + ($waitPids -join ','))\n"
        "$deadline = [DateTime]::UtcNow.AddSeconds(20)\n"
        "while ([DateTime]::UtcNow -lt $deadline) {\n"
        "    $alive = $false\n"
        "    foreach ($wp in $waitPids) {\n"
        "        $p = Get-Process -Id $wp -ErrorAction SilentlyContinue\n"
        "        if ($p -and -not $p.HasExited) {\n"
        "            if ($wp -eq $waitPids[0] -or $p.ProcessName -match '^(Launcher|Bloodborne|python)') {\n"
        "                $alive = $true\n"
        "            }\n"
        "        }\n"
        "    }\n"
        "    if (-not $alive) { break }\n"
        "    Start-Sleep -Milliseconds 250\n"
        "}\n"
        "# Also wait for any still-running process launched from this install (bin\\Bloodborne.exe\n"
        "# engine, bb-helper.exe): copying over a running engine leaves its DLL/EXE on the old build.\n"
        "$portPrefix = $portDir.TrimEnd('\\') + '\\'\n"
        "$selfPid = $PID\n"
        "$gameDeadline = [DateTime]::UtcNow.AddSeconds(180)\n"
        "$loggedWait = $false\n"
        "while ([DateTime]::UtcNow -lt $gameDeadline) {\n"
        "    $busy = @(Get-Process -ErrorAction SilentlyContinue | Where-Object {\n"
        "        $_.Id -ne $selfPid -and $(try { $_.Path -and $_.Path.StartsWith($portPrefix, [System.StringComparison]::OrdinalIgnoreCase) } catch { $false })\n"
        "    })\n"
        "    if ($busy.Count -eq 0) { break }\n"
        "    if (-not $loggedWait) {\n"
        "        Write-UpdLog ('Waiting for running game processes to exit: ' + (($busy | ForEach-Object { $_.ProcessName + '(' + $_.Id + ')' }) -join ','))\n"
        "        $loggedWait = $true\n"
        "    }\n"
        "    Start-Sleep -Milliseconds 500\n"
        "}\n"
        "Start-Sleep -Milliseconds 250\n"
        "$rcArgs = @($staged, $portDir, '/E', '/IS', '/IT', '/R:12', '/W:1', '/NFL', '/NDL', '/NJH', '/NJS', '/NP',\n"
        "            '/XF', 'bbport.ini', 'launcher-win.json', 'mods.json', 'patches.json',\n"
        "            '/XD', 'user', 'mods', 'logs', '.update_tmp')\n"
        "$rc = 99\n"
        "try {\n"
        "    & 'robocopy.exe' @rcArgs | Out-Null\n"
        "    $rc = $LASTEXITCODE\n"
        "} catch {\n"
        "    Write-UpdLog ('robocopy invoke error: ' + $_.Exception.Message)\n"
        "}\n"
        "Write-UpdLog ('robocopy exit code: ' + $rc)\n"
        "if ($rc -ge 8) {\n"
        "    $failed = New-Object System.Collections.Generic.List[string]\n"
        "    $prot = @('bbport.ini','launcher-win.json','mods.json','patches.json','user','mods','logs','.update_tmp')\n"
        "    Get-ChildItem -LiteralPath $staged -Recurse -File -Force | ForEach-Object {\n"
        "        $rel = $_.FullName.Substring($staged.Length).TrimStart('\\','/')\n"
        "        $top = ($rel -split '[\\\\/]')[0]\n"
        "        if ($prot -contains $top -or $top -like 'CUSA*') { return }\n"
        "        $dst = Join-Path $portDir $rel\n"
        "        $dstDir = Split-Path -Parent $dst\n"
        "        if ($dstDir -and -not (Test-Path -LiteralPath $dstDir)) { [void][System.IO.Directory]::CreateDirectory($dstDir) }\n"
        "        $ok = $false\n"
        "        for ($try = 0; $try -lt 20; $try++) {\n"
        "            try { [System.IO.File]::Copy($_.FullName, $dst, $true); $ok = $true; break }\n"
        "            catch { Start-Sleep -Milliseconds 500 }\n"
        "        }\n"
        "        if (-not $ok) { $failed.Add($rel) }\n"
        "    }\n"
        "    if ($failed.Count -eq 0) {\n"
        "        Write-UpdLog 'Fallback copy: all files applied'\n"
        "    } else {\n"
        "        Write-UpdLog ('Fallback copy FAILED for ' + $failed.Count + ' file(s): ' + (($failed | Select-Object -First 8) -join ', '))\n"
        "    }\n"
        "}\n"
        "if (Test-Path -LiteralPath $patchesBin) { Remove-Item -LiteralPath $patchesBin -Force -ErrorAction SilentlyContinue }\n"
        "if (Test-Path -LiteralPath $launchEnvTxt) { Remove-Item -LiteralPath $launchEnvTxt -Force -ErrorAction SilentlyContinue }\n"
        "if (-not (Test-Path -LiteralPath (Join-Path $portDir '.git'))) {\n"
        "    foreach ($obsRel in $obsoleteFiles) {\n"
        "        $obsPath = Join-Path $portDir $obsRel\n"
        "        if (Test-Path -LiteralPath $obsPath -PathType Leaf) {\n"
        "            Remove-Item -LiteralPath $obsPath -Force -ErrorAction SilentlyContinue\n"
        "        }\n"
        "    }\n"
        "    foreach ($pair in $obsoleteDirs) {\n"
        "        $obsDir = Join-Path $portDir $pair[0]\n"
        "        $repPath = Join-Path $portDir $pair[1]\n"
        "        if ((Test-Path -LiteralPath $obsDir -PathType Container) -and (Test-Path -LiteralPath $repPath)) {\n"
        "            Remove-Item -LiteralPath $obsDir -Recurse -Force -ErrorAction SilentlyContinue\n"
        "        }\n"
        "    }\n"
        "}\n"
        "for ($try = 0; $try -lt 5; $try++) {\n"
        "    if (-not (Test-Path -LiteralPath $tmpRoot)) { break }\n"
        "    Remove-Item -LiteralPath $tmpRoot -Recurse -Force -ErrorAction SilentlyContinue\n"
        "    if (Test-Path -LiteralPath $tmpRoot) { Start-Sleep -Milliseconds 250 }\n"
        "}\n"
        "Remove-Item Env:_MEIPASS2 -ErrorAction SilentlyContinue\n"
        "Remove-Item Env:PYINSTALLER_RESET_ENVIRONMENT -ErrorAction SilentlyContinue\n"
        "try {\n"
        "    Add-Type -Namespace Win32 -Name ShellRefresh -MemberDefinition '[DllImport(\"shell32.dll\")] public static extern void SHChangeNotify(int wEventId, int uFlags, IntPtr dwItem1, IntPtr dwItem2);' -ErrorAction SilentlyContinue\n"
        "    [Win32.ShellRefresh]::SHChangeNotify(0x08000000, 0, [IntPtr]::Zero, [IntPtr]::Zero)\n"
        "} catch {}\n"
        "try {\n"
        "    # Use .NET ProcessStartInfo directly so brackets (`[FitGirl Repack]`) in paths\n"
        "    # never trigger PowerShell Start-Process wildcard expansion.\n"
        "    $psi = New-Object System.Diagnostics.ProcessStartInfo\n"
        "    $psi.FileName = $relaunchExe\n"
        "    $psi.WorkingDirectory = $portDir\n"
        "    $psi.UseShellExecute = $false\n"
        "    if ($relaunchArgs.Count -gt 0) {\n"
        "        $quotedArgs = $relaunchArgs | ForEach-Object { '\"' + ($_ -replace '\"', '\\\"') + '\"' }\n"
        "        $psi.Arguments = ($quotedArgs -join ' ')\n"
        "    }\n"
        "    [void][System.Diagnostics.Process]::Start($psi)\n"
        "    Write-UpdLog ('Relaunched: ' + $relaunchExe)\n"
        "} catch {\n"
        "    Write-UpdLog ('Relaunch failed: ' + $_.Exception.Message)\n"
        "}\n"
    )
    encoded = base64.b64encode(ps_script.encode("utf-16-le")).decode("ascii")
    return ps_script, encoded


def _unwrap_single_root(staged: Path) -> Path:
    entries = [p for p in staged.iterdir()]
    if len(entries) == 1 and entries[0].is_dir() and entries[0].name not in ("out", "bin", "launcher", "scripts"):
        return entries[0]
    return staged


def download_and_apply_update(
    port_dir: Path,
    info: dict,
    progress_cb=None,
    is_windows: bool | None = None,
    channel: str | None = None,
) -> dict:
    """Downloads the release archive, verifies SHA-256, and applies the update safely.

    progress_cb(fraction: float, stage: str) is called periodically from the worker thread.
    Returns {"ok": True, "restarting_external": bool} or {"ok": False, "error": str}.
    """
    if is_windows is None:
        is_windows = sys.platform == "win32"
    if is_managed_by_recomplauncher():
        return {
            "ok": False,
            "managed_by_recomplauncher": True,
            "restarting_external": False,
            "error": "RecompLauncher keeps this up to date",
        }
    port_dir = Path(port_dir).resolve()
    tmp_root = port_dir / ".update_tmp"
    archive_name = str(info["archive_name"])
    archive_url = str(info["archive_url"])
    expected_sha = str(info["archive_sha256"]).lower()
    expected_size = int(info.get("archive_size") or 0)

    eff_channel = resolve_update_channel(port_dir, channel or str(info.get("channel") or ""))

    def report(frac: float, msg: str) -> None:
        if progress_cb:
            progress_cb(max(0.0, min(1.0, frac)), msg)

    try:
        report(0.01, "Checking latest GitHub release manifest...")
        fresh = check_for_update(port_dir, is_windows=is_windows, channel=eff_channel)
        if fresh.get("ok") and fresh.get("archive_sha256"):
            info = fresh
            archive_name = str(info["archive_name"])
            archive_url = str(info["archive_url"])
            expected_sha = str(info["archive_sha256"]).lower()
            expected_size = int(info.get("archive_size") or 0)
            if fresh.get("up_to_date"):
                report(1.0, "Already up to date!")
                return {
                    "ok": True,
                    "already_up_to_date": True,
                    "restarting_external": False,
                    "latest_info": fresh,
                }

        if tmp_root.exists():
            shutil.rmtree(tmp_root, ignore_errors=True)
        tmp_root.mkdir(parents=True, exist_ok=True)
        archive_path = tmp_root / archive_name

        report(0.02, "Connecting to GitHub Releases...")
        req = urllib.request.Request(
            archive_url,
            headers={
                "User-Agent": USER_AGENT,
                "Cache-Control": "no-cache, no-store, max-age=0",
                "Pragma": "no-cache",
            },
        )
        hasher = hashlib.sha256()
        downloaded = 0
        t0 = time.monotonic()

        with urllib.request.urlopen(req, timeout=30.0) as resp, archive_path.open("wb") as out_f:
            total = int(resp.headers.get("Content-Length") or expected_size or 0)
            while True:
                chunk = resp.read(256 * 1024)
                if not chunk:
                    break
                out_f.write(chunk)
                hasher.update(chunk)
                downloaded += len(chunk)
                elapsed = max(0.001, time.monotonic() - t0)
                speed_mb = (downloaded / (1024 * 1024)) / elapsed
                dl_mb = downloaded / (1024 * 1024)
                if total > 0:
                    tot_mb = total / (1024 * 1024)
                    frac = 0.02 + 0.78 * (downloaded / total)
                    report(frac, f"Downloading: {dl_mb:.1f} / {tot_mb:.1f} MB ({speed_mb:.1f} MB/s)")
                else:
                    report(0.40, f"Downloading: {dl_mb:.1f} MB ({speed_mb:.1f} MB/s)")

        report(0.82, "Verifying SHA-256 checksum...")
        actual_sha = hasher.hexdigest().lower()
        if actual_sha != expected_sha:
            # A hotfix or new release may have finished publishing mid-download; re-fetch
            # the manifest once over HTTPS and accept only if the fresh SHA-256 matches 1:1.
            report(0.84, "Re-checking release manifest...")
            recheck = check_for_update(port_dir, is_windows=is_windows, channel=eff_channel)
            if recheck.get("ok") and str(recheck.get("archive_sha256") or "").lower() == actual_sha:
                info = recheck
                expected_sha = actual_sha
            else:
                shutil.rmtree(tmp_root, ignore_errors=True)
                tag_lbl = str((recheck if recheck.get("ok") else info).get("tag") or "latest")
                return {
                    "ok": False,
                    "latest_info": recheck if recheck.get("ok") else info,
                    "error": (
                        f"SHA-256 mismatch ({tag_lbl})! Expected {expected_sha[:16]}..., "
                        f"got {actual_sha[:16]}.... Update aborted safely."
                    ),
                }

        report(0.86, "Extracting verified package...")
        extract_dir = tmp_root / "extracted"
        extract_dir.mkdir(parents=True, exist_ok=True)
        if archive_name.endswith(".zip"):
            _safe_extract_zip(archive_path, extract_dir)
        else:
            _safe_extract_tar(archive_path, extract_dir)
        archive_path.unlink(missing_ok=True)

        staged = _unwrap_single_root(extract_dir)
        for pname in PROTECTED_NAMES:
            cand = staged / pname
            if cand.is_symlink() or cand.is_file():
                cand.unlink(missing_ok=True)
            elif cand.is_dir():
                shutil.rmtree(cand, ignore_errors=True)

        core_list = WINDOWS_CORE_FILES if is_windows else LINUX_CORE_FILES
        core_hashes = {}
        for rel in core_list:
            p = staged / rel
            if p.is_file():
                core_hashes[rel] = sha256_file(p)

        version_state = {
            "tag": info.get("tag") or "latest",
            "commit": info.get("commit") or "",
            "archive_name": archive_name,
            "archive_sha256": actual_sha,
            "core_files": core_hashes,
            "updated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        (staged / VERSION_STATE_FILE).write_text(
            json.dumps(version_state, indent=2) + "\n", encoding="utf-8"
        )

        if is_windows:
            report(0.96, "Applying update & restarting Launcher...")
            pid = os.getpid()
            ppid = os.getppid()
            wait_pids = [pid] + ([ppid] if ppid and ppid != pid else [])
            relaunch_exe = Path(sys.executable).resolve()
            relaunch_args: list[str] = []
            if (port_dir / "Launcher.exe").is_file() or (staged / "Launcher.exe").is_file():
                relaunch_exe = port_dir / "Launcher.exe"
            else:
                relaunch_args = ["--launcher"]

            obsolete_win = (
                [rel for rel in WINDOWS_OBSOLETE_FILES if not (staged / rel).exists()]
                if not (port_dir / ".git").exists()
                else []
            )
            obsolete_dirs_win = (
                [(d, rep) for d, rep in OBSOLETE_DIRS if not (staged / d).exists() and (staged / rep).exists()]
                if not (port_dir / ".git").exists()
                else []
            )
            _, encoded_cmd = _build_windows_apply_ps_script(
                staged=staged,
                port_dir=port_dir,
                tmp_root=tmp_root,
                relaunch_exe=relaunch_exe,
                relaunch_args=relaunch_args,
                wait_pids=wait_pids,
                obsolete_files=obsolete_win,
                obsolete_dirs=obsolete_dirs_win,
            )
            sys_root = os.environ.get("SystemRoot") or r"C:\Windows"
            ps_full = Path(sys_root) / "System32" / "WindowsPowerShell" / "v1.0" / "powershell.exe"
            ps_bin = str(ps_full) if ps_full.is_file() else "powershell.exe"
            # IMPORTANT: Never combine CREATE_NO_WINDOW with DETACHED_PROCESS (mutually exclusive
            # on Windows and causes console utilities to spawn a stuck black window).
            flags = getattr(subprocess, "CREATE_NO_WINDOW", 0)
            subprocess.Popen(
                [
                    ps_bin,
                    "-NoProfile",
                    "-NonInteractive",
                    "-ExecutionPolicy",
                    "Bypass",
                    "-WindowStyle",
                    "Hidden",
                    "-EncodedCommand",
                    encoded_cmd,
                ],
                cwd=str(port_dir.parent),
                stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
                close_fds=True,
                creationflags=flags,
            )
            report(1.0, "Restarting...")
            return {"ok": True, "restarting_external": True, "latest_info": info}

        report(0.94, "Installing files atomically...")
        exec_names = {
            "play.sh",
            "launcher.sh",
            "run.sh",
            "bb-launcher",
            "bb-vulkan",
            "bb-probe",
            "probe",
            "bb-gpu-capabilities",
            "bb-coop-server",
        }
        for src_item in staged.rglob("*"):
            rel = src_item.relative_to(staged)
            if rel.parts and rel.parts[0] in PROTECTED_NAMES:
                continue
            dst_item = port_dir / rel
            if src_item.is_symlink():
                dst_item.parent.mkdir(parents=True, exist_ok=True)
                tmp_link = dst_item.parent / f".{dst_item.name}.upd"
                tmp_link.unlink(missing_ok=True)
                os.symlink(os.readlink(src_item), tmp_link)
                os.replace(tmp_link, dst_item)
            elif src_item.is_dir():
                if not dst_item.is_symlink():
                    dst_item.mkdir(parents=True, exist_ok=True)
            elif src_item.is_file():
                dst_item.parent.mkdir(parents=True, exist_ok=True)
                tmp_dst = dst_item.parent / f".{dst_item.name}.upd"
                shutil.copy2(src_item, tmp_dst)
                if src_item.name in exec_names:
                    tmp_dst.chmod(tmp_dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
                os.replace(tmp_dst, dst_item)

        # Clean up obsolete files and merged folders from older release layouts (never touch git dev checkouts).
        if not (port_dir / ".git").exists():
            for rel in LINUX_OBSOLETE_FILES:
                if (staged / rel).exists():
                    continue
                if rel == "run.sh" and not (port_dir / "scripts" / "run.sh").is_file():
                    continue
                obs = port_dir / rel
                if obs.is_file() or obs.is_symlink():
                    obs.unlink(missing_ok=True)
            for dir_rel, rep_rel in OBSOLETE_DIRS:
                if (staged / dir_rel).exists():
                    continue
                if not (port_dir / rep_rel).exists():
                    continue
                obs_dir = port_dir / dir_rel
                if obs_dir.is_dir() and not obs_dir.is_symlink():
                    shutil.rmtree(obs_dir, ignore_errors=True)

        # Invalidate cached binary patch table and launch manifest so updated scripts apply cleanly.
        (port_dir / "out" / "patches.bin").unlink(missing_ok=True)
        (port_dir / "out" / "launch_env.txt").unlink(missing_ok=True)

        shutil.rmtree(tmp_root, ignore_errors=True)
        report(1.0, "Update complete!")
        return {"ok": True, "restarting_external": False, "latest_info": info}
    except Exception as exc:
        shutil.rmtree(tmp_root, ignore_errors=True)
        return {"ok": False, "error": str(exc)}


def write_build_manifest(
    archive_path: Path,
    manifest_out_path: Path,
    version_out_path: Path,
    stage_root: Path,
    tag: str,
    commit: str,
    is_windows: bool,
) -> None:
    """Helper called by CI packaging scripts to emit `<platform>-manifest.json` and `.bbport-version.json`."""
    core_list = WINDOWS_CORE_FILES if is_windows else LINUX_CORE_FILES
    core_hashes = {}
    for rel in core_list:
        p = Path(stage_root) / rel
        if p.is_file():
            core_hashes[rel] = sha256_file(p)

    # First write .bbport-version.json if caller builds the archive after this, or update manifest after archive.
    version_payload = {
        "tag": tag,
        "commit": commit,
        "core_files": core_hashes,
        "built_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
    }
    if version_out_path:
        Path(version_out_path).write_text(json.dumps(version_payload, indent=2) + "\n", encoding="utf-8")

    if archive_path and Path(archive_path).is_file() and manifest_out_path:
        arc = Path(archive_path)
        manifest_payload = {
            "tag": tag,
            "commit": commit,
            "archive_name": arc.name,
            "archive_sha256": sha256_file(arc),
            "archive_size": arc.stat().st_size,
            "core_files": core_hashes,
            "published_at": version_payload["built_at"],
        }
        Path(manifest_out_path).write_text(json.dumps(manifest_payload, indent=2) + "\n", encoding="utf-8")


if __name__ == "__main__":
    for _stream in (sys.stdout, sys.stderr):
        if _stream is not None and hasattr(_stream, "reconfigure"):
            try:
                _stream.reconfigure(encoding="utf-8", errors="replace")
            except Exception:
                pass

    import argparse

    parser = argparse.ArgumentParser(description="Build manifest & SHA-256 updater helper")
    parser.add_argument("--write-version", metavar="OUT_JSON", help="Write .bbport-version.json for stage root")
    parser.add_argument(
        "--write-manifest",
        nargs=3,
        metavar=("ARCHIVE", "MANIFEST_JSON", "VERSION_JSON"),
        help="Write <platform>-manifest.json + .bbport-version.json after packaging archive",
    )
    parser.add_argument("--stage-root", default=".", help="Root directory containing packaged files")
    parser.add_argument("--windows", action="store_true", help="Use Windows core file list")
    parser.add_argument("--check-json", metavar="PORT_DIR", help="Check GitHub release manifest and print JSON")
    parser.add_argument("--apply-json", metavar="PORT_DIR", help="Download, verify SHA-256, and apply update; print progress lines")
    parser.add_argument(
        "--channel",
        choices=("auto", "stable", "beta"),
        default="auto",
        help="Update channel: auto (tracks Beta on -beta installs, Stable otherwise), stable, or beta",
    )
    args = parser.parse_args()
    cli_channel = None if args.channel == "auto" else args.channel

    if args.check_json:
        res = check_for_update(Path(args.check_json).resolve(), channel=cli_channel)
        print(json.dumps(res, ensure_ascii=False), flush=True)
        sys.exit(0)
    if args.apply_json:
        port_p = Path(args.apply_json).resolve()
        info = check_for_update(port_p, channel=cli_channel)
        if not info.get("ok"):
            print(json.dumps({"ok": False, "error": info.get("error", "check failed")}, ensure_ascii=False), flush=True)
            sys.exit(1)
        def _cb(frac, detail):
            pct = max(0, min(100, int(round(float(frac) * 100.0))))
            print(f"[UPD] {pct}|update|{detail}", flush=True)
        res = download_and_apply_update(port_p, info, progress_cb=_cb, channel=cli_channel)
        print("[UPD-RESULT] " + json.dumps(res, ensure_ascii=False), flush=True)
        sys.exit(0 if res.get("ok") else 1)

    def _git_out(cmd: list[str]) -> str:
        for cwd_opt in (str(Path(args.stage_root)), None):
            try:
                r = subprocess.run(cmd, cwd=cwd_opt, capture_output=True, text=True, timeout=3)
                if r.returncode == 0 and r.stdout.strip():
                    return r.stdout.strip()
            except Exception:
                pass
        return ""

    tag_val = (
        os.environ.get("BB_RELEASE_TAG")
        or os.environ.get("GITHUB_REF_NAME")
        or _git_out(["git", "describe", "--tags", "--abbrev=0"])
        or "v1.3.0"
    )
    if tag_val in ("main", "master", "beta"):
        tag_val = _git_out(["git", "describe", "--tags", "--abbrev=0"]) or tag_val
    sha_val = os.environ.get("GITHUB_SHA") or _git_out(["git", "rev-parse", "--short", "HEAD"]) or ""
    if args.write_version:
        write_build_manifest(
            Path(""), Path(""), Path(args.write_version), Path(args.stage_root), tag_val, sha_val, args.windows
        )
    if args.write_manifest:
        arc_p, man_p, ver_p = args.write_manifest
        write_build_manifest(
            Path(arc_p), Path(man_p), Path(ver_p), Path(args.stage_root), tag_val, sha_val, args.windows
        )

