#!/usr/bin/env python3
"""RA3Revo Unified Benchmark, Determinism Verification & Environment Isolation CLI.

Zero third-party dependencies (Python 3.8+ standard library only).

Usage:
    python bench.py setup                  # Auto-detect RA3 paths, save benchmarks/local.json, generate required maps
    python bench.py setup --build          # Same + build RA3RevoEngine.dll & ra3revo_inject.exe
    python bench.py doctor                 # Preflight check (PE fingerprint, SkuDef, DLL, maps, saves, running procs)
    python bench.py list                   # List scenarios and readiness status
    python bench.py verify M1_CollPileup   # Run RA3REVO_VERIFY=1 determinism gate (0 mismatches required)
    python bench.py run M1_CollPileup      # Run OFF -> ON -> VERIFY=1 into isolated benchmarks/runs/<id>/
    python bench.py run --all              # Run all vanilla scenarios from benchmarks/suite_manifest.json
"""

from __future__ import annotations

import argparse
import ctypes
import datetime
import json
import os
import pathlib
import platform
import re
import shutil
import statistics
import struct
import subprocess
import sys
import time
from dataclasses import dataclass, field
from typing import Any

if sys.platform == "win32":
    import winreg
else:
    winreg = None  # type: ignore[assignment]

REPO_ROOT = pathlib.Path(__file__).resolve().parent
ENGINE_DIR = REPO_ROOT / "engine"
BENCH_DIR = REPO_ROOT / "benchmarks"
RUNS_DIR = BENCH_DIR / "runs"
LOCAL_CFG_PATH = BENCH_DIR / "local.json"
MANIFEST_PATH = BENCH_DIR / "suite_manifest.json"
DLL_PATH = ENGINE_DIR / "RA3RevoEngine.dll"
INJECTOR_PATH = ENGINE_DIR / "ra3revo_inject.exe"
BUILD_SCRIPT = ENGINE_DIR / "build.ps1"
MAP_GEN_SCRIPT = REPO_ROOT / "make_stress_map.py"
LIVE_LOG_PATH = ENGINE_DIR / "ra3revo_profile.log"
LIVE_CSV_PATH = ENGINE_DIR / "ra3revo_frames.csv"

EXPECTED_IMAGE_BASE = 0x00400000
EXPECTED_TIMESTAMP = 0x4A53BB67
EXPECTED_IMAGE_SIZE = 0x0093B000

ALL_OPT_FUNCS = [
    "Coll_Stage1_998010",
    "Coll_Stage3_NarrowMT",
    "Team_Update_842D90",
    "Squad_70CAC0",
    "Path_69C160",
    "Path_690680",
    "AIStrat_Target_8C8E60",
    "AIBld_Score_8939C0",
    "AIPwrAdv_89AE70",
    "AIHasObj_89B9F0",
    "BuildGrid_4E7950",
    "FlagDiff_6EF5A0",
    "LocomPick_73ABC0",
    "NuggetEvt_726740",
    "TgtFind_836A80",
    "TgtSupp_835770",
    "AIMicro_Sensor_8C6780",
    "AIStrat_Cent_89D590",
]


@dataclass
class ResolvedEnv:
    game_dir: pathlib.Path | None
    game_exe: pathlib.Path | None
    skudef: pathlib.Path | None
    maps_dir: pathlib.Path
    big_path: pathlib.Path | None
    source: str


def _load_local_cfg() -> dict[str, Any]:
    if LOCAL_CFG_PATH.is_file():
        try:
            return json.loads(LOCAL_CFG_PATH.read_text(encoding="utf-8"))
        except Exception:
            return {}
    return {}


def _read_reg_str(root: int, subkey: str, value_name: str) -> str | None:
    if winreg is None:
        return None
    try:
        with winreg.OpenKey(root, subkey) as k:
            val, _ = winreg.QueryValueEx(k, value_name)
            if isinstance(val, str) and val.strip():
                return val.strip().rstrip("\\/")
    except OSError:
        return None
    return None


def _discover_steam_ra3_dirs() -> list[pathlib.Path]:
    out: list[pathlib.Path] = []
    if winreg is None:
        return out
    steam_roots = [
        _read_reg_str(winreg.HKEY_CURRENT_USER, r"Software\Valve\Steam", "SteamPath"),
        _read_reg_str(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\WOW6432Node\Valve\Steam", "InstallPath"),
        _read_reg_str(winreg.HKEY_LOCAL_MACHINE, r"SOFTWARE\Valve\Steam", "InstallPath"),
    ]
    lib_roots: list[pathlib.Path] = []
    for sr in steam_roots:
        if not sr:
            continue
        p = pathlib.Path(sr)
        if p.is_dir() and p not in lib_roots:
            lib_roots.append(p)
        vdf = p / "steamapps" / "libraryfolders.vdf"
        if vdf.is_file():
            try:
                txt = vdf.read_text(encoding="utf-8", errors="ignore")
                for m in re.finditer(r'"path"\s+"([^"]+)"', txt):
                    lp = pathlib.Path(m.group(1).replace("\\\\", "\\"))
                    if lp.is_dir() and lp not in lib_roots:
                        lib_roots.append(lp)
            except OSError:
                pass
    for lr in lib_roots:
        cand = lr / "steamapps" / "common" / "Command and Conquer Red Alert 3"
        if cand.is_dir() and cand not in out:
            out.append(cand)
    return out


def _detect_game_dir() -> tuple[pathlib.Path | None, str]:
    candidates: list[tuple[pathlib.Path, str]] = []
    if winreg is not None:
        for key in (
            r"SOFTWARE\WOW6432Node\Electronic Arts\Electronic Arts\Red Alert 3",
            r"SOFTWARE\Electronic Arts\Electronic Arts\Red Alert 3",
        ):
            val = _read_reg_str(winreg.HKEY_LOCAL_MACHINE, key, "Install Dir")
            if val:
                candidates.append((pathlib.Path(val), f"registry:{key}"))
    for sp in _discover_steam_ra3_dirs():
        candidates.append((sp, "steam"))
    for drive in ("C:", "D:", "E:", "F:"):
        for rel in (
            r"Program Files (x86)\Electronic Arts\Red Alert 3",
            r"Program Files\Electronic Arts\Red Alert 3",
            r"Program Files\EA Games\Command and Conquer Red Alert 3",
            r"Electronic Arts\Red Alert 3",
            r"Games\Red Alert 3",
        ):
            candidates.append((pathlib.Path(drive + "\\" + rel), "common-path"))

    for cand, src in candidates:
        if (cand / "Data" / "ra3_1.12.game").is_file():
            return cand, src
    return None, "not-found"


def _pick_skudef(game_dir: pathlib.Path | None) -> pathlib.Path | None:
    if not game_dir or not game_dir.is_dir():
        return None
    skus = sorted(game_dir.glob("RA3_*_1.12.SkuDef"))
    if not skus:
        return None
    # Prefer English or Traditional Chinese if multiple exist, deterministically sorted
    for pref in ("RA3_english_1.12.SkuDef", "RA3_chinese_t_1.12.SkuDef", "RA3_chinese_s_1.12.SkuDef"):
        p = game_dir / pref
        if p.is_file():
            return p
    return skus[0]


def resolve_env(args: argparse.Namespace) -> ResolvedEnv:
    local_cfg = _load_local_cfg()

    # Priority: CLI -> benchmarks/local.json -> env vars -> auto-discovery
    game_dir: pathlib.Path | None = None
    src = "unset"
    if getattr(args, "game_dir", None):
        game_dir = pathlib.Path(args.game_dir)
        src = "cli:--game-dir"
    elif local_cfg.get("game_dir"):
        game_dir = pathlib.Path(local_cfg["game_dir"])
        src = "benchmarks/local.json"
    elif os.environ.get("RA3_DIR"):
        game_dir = pathlib.Path(os.environ["RA3_DIR"])
        src = "env:RA3_DIR"
    else:
        game_dir, src = _detect_game_dir()

    skudef: pathlib.Path | None = None
    if getattr(args, "skudef", None):
        skudef = pathlib.Path(args.skudef)
    elif local_cfg.get("skudef"):
        skudef = pathlib.Path(local_cfg["skudef"])
    elif os.environ.get("RA3_SKUDEF"):
        skudef = pathlib.Path(os.environ["RA3_SKUDEF"])
    else:
        skudef = _pick_skudef(game_dir)

    if getattr(args, "maps_dir", None):
        maps_dir = pathlib.Path(args.maps_dir)
    elif local_cfg.get("maps_dir"):
        maps_dir = pathlib.Path(local_cfg["maps_dir"])
    elif os.environ.get("RA3_MAPS_DIR"):
        maps_dir = pathlib.Path(os.environ["RA3_MAPS_DIR"])
    else:
        appdata = os.environ.get("APPDATA", str(pathlib.Path.home() / "AppData" / "Roaming"))
        maps_dir = pathlib.Path(appdata) / "Red Alert 3" / "Maps"

    game_exe = (game_dir / "Data" / "ra3_1.12.game") if game_dir else None
    big_path = (game_dir / "Data" / "MapsMultiplayer.big") if game_dir else None
    return ResolvedEnv(game_dir=game_dir, game_exe=game_exe, skudef=skudef, maps_dir=maps_dir, big_path=big_path, source=src)


def verify_ra3_binary(exe_path: pathlib.Path) -> tuple[bool, str]:
    if not exe_path.is_file():
        return False, f"File not found: {exe_path}"
    try:
        with exe_path.open("rb") as f:
            hdr = f.read(4096)
        if hdr[:2] != b"MZ":
            return False, "Invalid DOS header (not MZ)"
        pe_off = struct.unpack_from("<I", hdr, 0x3C)[0]
        if pe_off + 96 > len(hdr):
            with exe_path.open("rb") as f:
                f.seek(pe_off)
                pe = f.read(96)
        else:
            pe = hdr[pe_off : pe_off + 96]
        if pe[:4] != b"PE\x00\x00":
            return False, "Invalid PE signature"
        timestamp = struct.unpack_from("<I", pe, 8)[0]
        img_base = struct.unpack_from("<I", pe, 24 + 28)[0]
        size_of_image = struct.unpack_from("<I", pe, 24 + 56)[0]
        ok = (
            img_base == EXPECTED_IMAGE_BASE
            and timestamp == EXPECTED_TIMESTAMP
            and size_of_image == EXPECTED_IMAGE_SIZE
        )
        msg = f"ImageBase=0x{img_base:08X} Timestamp=0x{timestamp:08X} SizeOfImage=0x{size_of_image:08X}"
        if not ok:
            msg += (
                f" (expected ImageBase=0x{EXPECTED_IMAGE_BASE:08X} "
                f"Timestamp=0x{EXPECTED_TIMESTAMP:08X} SizeOfImage=0x{EXPECTED_IMAGE_SIZE:08X})"
            )
        return ok, msg
    except Exception as exc:
        return False, f"PE read error: {exc}"


def list_running_ra3_pids() -> list[int]:
    if sys.platform != "win32":
        return []
    try:
        out = subprocess.check_output(
            ["tasklist", "/FI", "IMAGENAME eq ra3_1.12.game", "/FO", "CSV", "/NH"],
            text=True,
            stderr=subprocess.DEVNULL,
        )
        pids: list[int] = []
        for line in out.splitlines():
            line = line.strip()
            if not line or "INFO:" in line:
                continue
            parts = [p.strip('"') for p in line.split(",")]
            if len(parts) >= 2 and parts[0].lower().startswith("ra3_1.12") and parts[1].isdigit():
                pids.append(int(parts[1]))
        return pids
    except Exception:
        return []


def wait_for_ra3_exit(timeout_sec: float = 15.0) -> bool:
    deadline = time.monotonic() + timeout_sec
    while time.monotonic() < deadline:
        if not list_running_ra3_pids():
            time.sleep(0.5)
            return True
        time.sleep(0.25)
    return not list_running_ra3_pids()


def load_manifest() -> dict[str, Any]:
    if not MANIFEST_PATH.is_file():
        raise FileNotFoundError(f"Manifest not found: {MANIFEST_PATH}")
    return json.loads(MANIFEST_PATH.read_text(encoding="utf-8"))


def map_file_path(maps_dir: pathlib.Path, map_name: str) -> pathlib.Path:
    return maps_dir / map_name / f"{map_name}.map"


def ensure_required_map(env: ResolvedEnv, scenario: dict[str, Any], *, auto_generate: bool) -> tuple[bool, str]:
    req_map = scenario.get("requiredMap") or scenario.get("mapName")
    if not req_map:
        return True, "no map requirement"
    mp = map_file_path(env.maps_dir, req_map)
    if mp.is_file():
        return True, str(mp)

    preset = scenario.get("mapPreset")
    if not preset:
        return False, f"Missing external map '{req_map}' at {mp} (install the mod/map manually)."
    if not auto_generate:
        return (
            False,
            f"Missing benchmark map '{req_map}' at {mp}. Run `python bench.py setup` or "
            f"`python make_stress_map.py --preset {preset}` first.",
        )
    if not env.big_path or not env.big_path.is_file():
        return False, f"Cannot auto-generate '{req_map}': MapsMultiplayer.big not found at {env.big_path}."

    print(f"[Maps] Auto-generating missing map '{req_map}' (preset={preset}) into {mp.parent} ...")
    cmd = [
        sys.executable,
        str(MAP_GEN_SCRIPT),
        "--big",
        str(env.big_path),
        "--preset",
        str(preset),
        "--out-dir",
        str(mp.parent),
    ]
    res = subprocess.run(cmd, cwd=str(REPO_ROOT))
    if res.returncode != 0 or not mp.is_file():
        return False, f"make_stress_map.py failed for preset '{preset}' (rc={res.returncode})."
    return True, f"generated -> {mp}"


def get_git_meta() -> dict[str, Any]:
    meta: dict[str, Any] = {"commit": "unknown", "dirty": False}
    try:
        meta["commit"] = subprocess.check_output(
            ["git", "rev-parse", "--short", "HEAD"], cwd=str(REPO_ROOT), text=True, stderr=subprocess.DEVNULL
        ).strip()
        st = subprocess.check_output(
            ["git", "status", "--porcelain"], cwd=str(REPO_ROOT), text=True, stderr=subprocess.DEVNULL
        ).strip()
        meta["dirty"] = bool(st)
    except Exception:
        pass
    return meta


@dataclass
class ParsedLog:
    avg_fps: float = 0.0
    p10_fps: float = 0.0
    avg_sim_hz: float = 0.0
    sim_frames: int = 0
    fpu_cw: str = ""
    mxcsr: str = ""
    reg_modules: int = 0
    reuse_line: str = ""
    funcs: dict[str, dict[str, float]] = field(default_factory=dict)
    verify_total: int = 0
    verify_mismatches: int = 0
    verify_benign470: int = 0
    verify_hooks: dict[str, int] = field(default_factory=dict)


def parse_profile_log(log_path: pathlib.Path) -> ParsedLog:
    res = ParsedLog()
    if not log_path.is_file():
        return res
    text = log_path.read_text(encoding="utf-8", errors="ignore")
    fps_vals: list[float] = []
    sim_vals: list[float] = []
    for ln in text.splitlines():
        m = re.search(r"RenderFPS:\s*([0-9.]+)\s*\|\s*SimHz:\s*([0-9.]+)\s*\(frame=(\d+),\s*\+(\d+)\)", ln)
        if m:
            df = int(m.group(4))
            if df > 0:
                fps_vals.append(float(m.group(1)))
                sim_vals.append(float(m.group(2)))
                res.sim_frames += df
            continue
        m = re.search(r"FPU=(0x[0-9A-Fa-f]+)\s+MXCSR=(0x[0-9A-Fa-f]+)", ln)
        if m:
            res.fpu_cw = m.group(1)
            res.mxcsr = m.group(2)
            continue
        m = re.search(r"\[REG\]\s+Installing\s+(\d+)\s+registered optimization modules", ln)
        if m:
            res.reg_modules = int(m.group(1))
            continue
        m = re.match(
            r"^\[OPT-CUM\]\s+(\S+)\s+calls=(\d+)\s+fast=(\d+)\s+total_ms=\s*([0-9.]+)\s+avg_us=\s*([0-9.]+)\s+max_ms=\s*([0-9.]+)",
            ln,
        )
        if m:
            res.funcs[m.group(1)] = {
                "calls": float(m.group(2)),
                "fast": float(m.group(3)),
                "total_ms": float(m.group(4)),
                "avg_us": float(m.group(5)),
                "max_ms": float(m.group(6)),
            }
            continue
        m = re.match(r"^\[OPT-REUSE\]\s+(.+)$", ln)
        if m:
            res.reuse_line = m.group(1).strip()
            continue
        m = re.search(
            r"\[VERIFY\]\s+TotalChecks=(\d+)\s*\|\s*Mismatches=(\d+)\s*\|\s*Benign470=(\d+)\s*\|\s*\(([^)]+)\)",
            ln,
        )
        if m:
            res.verify_total = int(m.group(1))
            res.verify_mismatches = int(m.group(2))
            res.verify_benign470 = int(m.group(3))
            for pair in m.group(4).split(","):
                kv = pair.strip().split("=")
                if len(kv) == 2 and kv[1].strip().isdigit():
                    res.verify_hooks[kv[0].strip()] = int(kv[1].strip())

    if fps_vals:
        res.avg_fps = statistics.fmean(fps_vals)
        s_fps = sorted(fps_vals)
        res.p10_fps = s_fps[max(0, int(0.10 * (len(s_fps) - 1)))]
    if sim_vals:
        res.avg_sim_hz = statistics.fmean(sim_vals)
    return res


def run_single_capture(
    env: ResolvedEnv,
    save_path: pathlib.Path,
    out_log: pathlib.Path,
    out_csv: pathlib.Path,
    *,
    duration_sec: int,
    warmup_sec: int,
    load_timeout_sec: int,
    extra_env: dict[str, str],
    stage_label: str,
) -> ParsedLog:
    if list_running_ra3_pids():
        raise RuntimeError(
            f"ra3_1.12.game is already running (PIDs={list_running_ra3_pids()}). Close it before running benchmarks."
        )
    assert env.game_exe is not None and env.skudef is not None

    # Clean stale live outputs & flag files in engine/
    for p in (LIVE_LOG_PATH, LIVE_CSV_PATH):
        if p.exists():
            p.unlink()
    for fl in ENGINE_DIR.glob("ra3revo_*.flag"):
        fl.unlink()

    child_env = os.environ.copy()
    # Scrub any host RA3REVO_* flags so each stage runs with an exact clean environment
    for k in list(child_env.keys()):
        if k.startswith("RA3REVO_"):
            child_env.pop(k, None)
    child_env.update(extra_env)

    cmd = [
        str(env.game_exe),
        "-win",
        "-xres",
        "800",
        "-yres",
        "600",
        "-config",
        str(env.skudef),
        "-file",
        str(save_path.resolve()),
    ]
    print(f"  [{stage_label}] Launching {env.game_exe.name} ({save_path.name}, {duration_sec}s)...")
    proc = subprocess.Popen(cmd, cwd=str(env.skudef.parent), env=child_env)
    try:
        # Give the process a moment to initialize before injecting
        time.sleep(1.0)
        if proc.poll() is not None:
            raise RuntimeError(f"ra3_1.12.game exited prematurely (code={proc.returncode})")

        inj = subprocess.run(
            [str(INJECTOR_PATH), "--no-tail"],
            cwd=str(ENGINE_DIR),
            capture_output=True,
            text=True,
        )
        if inj.returncode != 0:
            raise RuntimeError(f"Injector failed (rc={inj.returncode}): {inj.stdout.strip()} {inj.stderr.strip()}")

        # Wait until live simulation frames appear in ra3revo_profile.log
        sim_started = False
        t_wait_end = time.monotonic() + load_timeout_sec
        while time.monotonic() < t_wait_end:
            if proc.poll() is not None:
                raise RuntimeError(f"ra3_1.12.game exited while loading savegame (code={proc.returncode})")
            if LIVE_LOG_PATH.is_file():
                txt = LIVE_LOG_PATH.read_text(encoding="utf-8", errors="ignore")
                if re.search(r"SimHz:\s*[0-9.]+\s*\(frame=\d+,\s*\+[1-9]\d*\)", txt):
                    sim_started = True
                    break
            time.sleep(0.4)
        if not sim_started:
            raise RuntimeError(f"Timed out after {load_timeout_sec}s waiting for simulation frames.")

        # Capture warmup + measurement duration
        total_wait = warmup_sec + duration_sec
        t_cap_end = time.monotonic() + total_wait
        early_exit_code: int | None = None
        while time.monotonic() < t_cap_end:
            rc = proc.poll()
            if rc is not None:
                early_exit_code = rc
                break
            time.sleep(0.5)
    finally:
        if proc.poll() is None:
            proc.terminate()
            try:
                proc.wait(timeout=8)
            except subprocess.TimeoutExpired:
                proc.kill()
                proc.wait(timeout=5)
        wait_for_ra3_exit(timeout_sec=15.0)

    # Move logs into isolated run directory so engine/ stays spotless
    if LIVE_LOG_PATH.is_file():
        shutil.move(str(LIVE_LOG_PATH), str(out_log))
    if LIVE_CSV_PATH.is_file():
        shutil.move(str(LIVE_CSV_PATH), str(out_csv))

    if out_log.is_file():
        txt = out_log.read_text(encoding="utf-8", errors="ignore")
        if "[RA3REVO CRASH CAUGHT]" in txt:
            raise RuntimeError(f"[{stage_label}] CRASH detected in {out_log} (exit_code={early_exit_code})!")
    if early_exit_code is not None and early_exit_code != 0:
        raise RuntimeError(f"[{stage_label}] ra3_1.12.game exited prematurely with code {early_exit_code} (see {out_log})!")

    return parse_profile_log(out_log)


def evaluate_verify_gate(scenario: dict[str, Any], ver: ParsedLog) -> tuple[bool, list[dict[str, Any]]]:
    targets = scenario.get("targets", {})
    rows: list[dict[str, Any]] = []
    all_ok = True
    if ver.verify_total == 0 or ver.verify_mismatches > 0:
        all_ok = False
    for fn in ALL_OPT_FUNCS:
        t = targets.get(fn)
        is_target = t is not None
        chk = 0
        min_v = 0
        if is_target:
            min_v = int(t.get("minVerify", 0))
            for k in t.get("verifyKeys", []):
                chk += ver.verify_hooks.get(k, 0)
        if ver.verify_mismatches > 0 and is_target:
            status = "FAIL"
            all_ok = False
        elif not is_target:
            status = "INFO"
        elif chk >= min_v:
            status = "PASS"
        else:
            status = "UNCOVERED"
            all_ok = False
        rows.append({"func": fn, "target": is_target, "checks": chk, "min_verify": min_v, "status": status})
    return all_ok, rows


def render_scorecard_md(
    scenario: dict[str, Any],
    run_meta: dict[str, Any],
    off_p: ParsedLog | None,
    on_p: ParsedLog | None,
    ver_p: ParsedLog | None,
    gate_rows: list[dict[str, Any]],
) -> str:
    lines: list[str] = []
    lines.append(f"# RA3Revo Benchmark Scorecard — {scenario['id']}\n")
    lines.append(f"- **Timestamp**: `{run_meta['timestamp']}`")
    lines.append(f"- **Git Commit**: `{run_meta['git']['commit']}` (dirty={run_meta['git']['dirty']})")
    lines.append(f"- **Scenario**: `{scenario['id']}` — {scenario['purpose']}")
    lines.append(f"- **Savegame**: `{scenario['saveFile']}` | **Map**: `{scenario.get('requiredMap', scenario.get('mapName'))}`")
    lines.append(f"- **Controls**: `F7={'OFF' if run_meta['no_f7'] else 'ON'}` | **Duration**: `{run_meta['duration_sec']}s`")
    if on_p and on_p.fpu_cw:
        lines.append(f"- **Worker FPU Sync**: `FPU={on_p.fpu_cw} MXCSR={on_p.mxcsr}` | **Registered Modules**: `{on_p.reg_modules}`")
    elif ver_p and ver_p.fpu_cw:
        lines.append(f"- **Worker FPU Sync**: `FPU={ver_p.fpu_cw} MXCSR={ver_p.mxcsr}` | **Registered Modules**: `{ver_p.reg_modules}`")
    if off_p and on_p and off_p.avg_fps > 0:
        spd = on_p.avg_fps / off_p.avg_fps
        lines.append(
            f"- **Overall FPS**: `{off_p.avg_fps:.2f} -> {on_p.avg_fps:.2f}` (**{spd:.2f}x**) | "
            f"P10: `{off_p.p10_fps:.2f} -> {on_p.p10_fps:.2f}` | SimFrames `OFF={off_p.sim_frames}, ON={on_p.sim_frames}`"
        )
    if ver_p:
        lines.append(
            f"- **Determinism (`RA3REVO_VERIFY=1`)**: `TotalChecks={ver_p.verify_total:,}`, "
            f"`Mismatches={ver_p.verify_mismatches}`, `Benign470={ver_p.verify_benign470:,}`"
        )
    lines.append("")
    lines.append("| Function | Target | Calls (OFF / ON) | Avg us (OFF -> ON) | CallSpd | Verify Checks | Status |")
    lines.append("| :--- | :---: | :---: | :---: | :---: | :---: | :---: |")
    row_by_fn = {r["func"]: r for r in gate_rows}
    for fn in ALL_OPT_FUNCS:
        fo = off_p.funcs.get(fn) if off_p else None
        fn_on = on_p.funcs.get(fn) if on_p else None
        gr = row_by_fn.get(fn, {"target": False, "checks": 0, "status": "INFO"})
        c_off = int(fo["calls"]) if fo else 0
        c_on = int(fn_on["calls"]) if fn_on else 0
        u_off = fo["avg_us"] if fo else 0.0
        u_on = fn_on["avg_us"] if fn_on else 0.0
        spd_s = f"**{u_off / u_on:.2f}x**" if (u_off > 0 and u_on > 0) else "-"
        t_s = "YES" if gr["target"] else "-"
        lines.append(
            f"| `{fn}` | {t_s} | {c_off} / {c_on} | {u_off:.2f} -> {u_on:.2f} | {spd_s} | {gr['checks']:,} | **{gr['status']}** |"
        )
    lines.append("")
    return "\n".join(lines)


# ---------------------------------------------------------------------------
# Subcommands
# ---------------------------------------------------------------------------
def cmd_doctor(args: argparse.Namespace) -> int:
    env = resolve_env(args)
    manifest = load_manifest()
    git_meta = get_git_meta()

    print("================ RA3Revo Environment Doctor ================")
    print(f"  Repo Root   : {REPO_ROOT}")
    print(f"  Git Commit  : {git_meta['commit']} (dirty={git_meta['dirty']})")
    print(f"  Python      : {platform.python_version()} ({sys.executable})")
    print(f"  Local Cfg   : {LOCAL_CFG_PATH} ({'EXISTS' if LOCAL_CFG_PATH.is_file() else 'not created'})")
    print(f"  Game Dir    : {env.game_dir} (via {env.source})")

    problems = 0
    if env.game_exe:
        ok, msg = verify_ra3_binary(env.game_exe)
        print(f"  ra3_1.12    : {'[OK]' if ok else '[FAIL]'} {env.game_exe} — {msg}")
        if not ok:
            problems += 1
    else:
        print("  ra3_1.12    : [FAIL] Not detected. Run `python bench.py setup --game-dir <path>`")
        problems += 1

    sku_ok = bool(env.skudef and env.skudef.is_file())
    print(f"  SkuDef      : {'[OK]' if sku_ok else '[FAIL]'} {env.skudef}")
    if not sku_ok:
        problems += 1

    big_ok = bool(env.big_path and env.big_path.is_file())
    print(f"  Maps.big    : {'[OK]' if big_ok else '[WARN]'} {env.big_path}")
    print(f"  Maps Dir    : {env.maps_dir}")

    dll_ok = DLL_PATH.is_file() and INJECTOR_PATH.is_file()
    print(
        f"  Engine Bin  : {'[OK]' if dll_ok else '[MISSING]'} "
        f"DLL={'OK' if DLL_PATH.is_file() else 'MISSING'}, Injector={'OK' if INJECTOR_PATH.is_file() else 'MISSING'}"
    )
    if not dll_ok:
        problems += 1

    running = list_running_ra3_pids()
    print(f"  Running RA3 : {'[WARN] PIDs=' + str(running) if running else '[OK] none'}")

    print("\n  Scenarios:")
    for sc in manifest.get("scenarios", []):
        sf = REPO_ROOT / sc["saveFile"]
        req_map = sc.get("requiredMap") or sc.get("mapName")
        mp = map_file_path(env.maps_dir, req_map) if req_map else None
        save_ok = sf.is_file()
        map_ok = bool(mp and mp.is_file())
        preset = sc.get("mapPreset")
        if save_ok and map_ok:
            st = "READY"
        elif save_ok and not map_ok and preset:
            st = f"MAP_MISSING (auto-gen via preset={preset})"
        else:
            st = f"NOT_READY (save={'OK' if save_ok else 'MISSING'}, map={'OK' if map_ok else 'MISSING'})"
        print(f"    - {sc['id']:16s} [{sc['mode']:13s}] {st}")

    print("============================================================")
    return 0 if problems == 0 else 1


def cmd_setup(args: argparse.Namespace) -> int:
    env = resolve_env(args)
    if not env.game_dir or not env.game_exe or not env.game_exe.is_file():
        print("[ERROR] Could not locate Red Alert 3 (Data\\ra3_1.12.game).")
        print("        Re-run with: python bench.py setup --game-dir \"D:\\path\\to\\Red Alert 3\"")
        return 1

    ok, msg = verify_ra3_binary(env.game_exe)
    if not ok:
        print(f"[ERROR] {env.game_exe} failed PE fingerprint check: {msg}")
        return 1

    cfg = {
        "game_dir": str(env.game_dir),
        "skudef": str(env.skudef) if env.skudef else "",
        "maps_dir": str(env.maps_dir),
    }
    BENCH_DIR.mkdir(parents=True, exist_ok=True)
    LOCAL_CFG_PATH.write_text(json.dumps(cfg, indent=2), encoding="utf-8")
    print(f"[OK] Saved local environment config to {LOCAL_CFG_PATH}")

    # Generate all required vanilla benchmark maps if missing
    manifest = load_manifest()
    for sc in manifest.get("scenarios", []):
        if sc.get("mode") != "vanilla":
            continue
        ok_m, m_msg = ensure_required_map(env, sc, auto_generate=True)
        print(f"  [Map] {sc['id']:16s} -> {'OK' if ok_m else 'FAIL'} ({m_msg})")
        if not ok_m:
            return 1

    if args.build or not (DLL_PATH.is_file() and INJECTOR_PATH.is_file()):
        print("[Build] Compiling RA3RevoEngine.dll + ra3revo_inject.exe via engine/build.ps1 ...")
        res = subprocess.run(
            ["powershell", "-ExecutionPolicy", "Bypass", "-File", str(BUILD_SCRIPT)],
            cwd=str(REPO_ROOT),
        )
        if res.returncode != 0:
            return res.returncode

    print("[DONE] Setup complete. Run `python bench.py doctor` or `python bench.py verify M1_CollPileup`.")
    return 0


def cmd_list(args: argparse.Namespace) -> int:
    env = resolve_env(args)
    manifest = load_manifest()
    print(f"{'ID':16s} {'Mode':14s} {'Save':8s} {'Map':10s} Purpose")
    print("-" * 100)
    for sc in manifest.get("scenarios", []):
        sf = REPO_ROOT / sc["saveFile"]
        req_map = sc.get("requiredMap") or sc.get("mapName")
        mp = map_file_path(env.maps_dir, req_map) if req_map else None
        s_ok = "OK" if sf.is_file() else "MISSING"
        m_ok = "OK" if (mp and mp.is_file()) else ("AUTO-GEN" if sc.get("mapPreset") else "EXTERNAL")
        print(f"{sc['id']:16s} {sc['mode']:14s} {s_ok:8s} {m_ok:10s} {sc['purpose']}")
    return 0


def _select_scenarios(manifest: dict[str, Any], names: list[str], run_all: bool) -> list[dict[str, Any]]:
    all_sc = manifest.get("scenarios", [])
    by_id = {s["id"]: s for s in all_sc}
    if run_all:
        return [s for s in all_sc if s.get("mode") == "vanilla"]
    if not names:
        raise ValueError("Specify one or more scenario IDs (e.g. M1_CollPileup) or pass --all.")
    out: list[dict[str, Any]] = []
    for n in names:
        if n not in by_id:
            raise ValueError(f"Unknown scenario '{n}'. Available: {', '.join(by_id.keys())}")
        out.append(by_id[n])
    return out


def _execute_scenarios(args: argparse.Namespace, *, verify_only: bool) -> int:
    env = resolve_env(args)
    if not env.game_exe or not env.skudef:
        print("[ERROR] Game environment not resolved. Run `python bench.py setup` first.")
        return 1
    ok_pe, msg_pe = verify_ra3_binary(env.game_exe)
    if not ok_pe:
        print(f"[ERROR] Binary verification failed: {msg_pe}")
        return 1
    if not DLL_PATH.is_file() or not INJECTOR_PATH.is_file():
        print("[ERROR] Missing engine binaries. Run `python bench.py setup --build` or `.\\engine\\build.ps1`.")
        return 1

    manifest = load_manifest()
    scenarios = _select_scenarios(manifest, args.scenarios, args.all)
    overall_rc = 0

    for sc in scenarios:
        if sc.get("mode") != "vanilla":
            print(f"[SKIP] {sc['id']} uses mode={sc['mode']} (launch via CoronaLauncher with RA3REVO_AUTO_ABV=1).")
            continue
        save_path = REPO_ROOT / sc["saveFile"]
        if not save_path.is_file():
            print(f"[FAIL] Savegame not found: {save_path}")
            overall_rc = 1
            continue

        ok_map, map_msg = ensure_required_map(env, sc, auto_generate=(not args.strict_maps))
        if not ok_map:
            print(f"[FAIL] {sc['id']}: {map_msg}")
            overall_rc = 1
            continue

        dur = args.duration if args.duration > 0 else int(sc.get("durationSec", 14))
        ts = datetime.datetime.now().strftime("%Y%m%d_%H%M%S")
        suffix = "verify" if verify_only else "eval"
        run_dir = RUNS_DIR / f"{ts}_{sc['id']}_{suffix}"
        run_dir.mkdir(parents=True, exist_ok=True)

        run_meta = {
            "timestamp": ts,
            "scenario": sc["id"],
            "mode": suffix,
            "duration_sec": dur,
            "no_f7": bool(args.no_f7),
            "game_exe": str(env.game_exe),
            "skudef": str(env.skudef),
            "maps_dir": str(env.maps_dir),
            "save_file": str(save_path),
            "cpu": platform.processor(),
            "os": platform.platform(),
            "git": get_git_meta(),
        }
        (run_dir / "run_meta.json").write_text(json.dumps(run_meta, indent=2), encoding="utf-8")

        base_env: dict[str, str] = {}
        if args.no_f7:
            base_env["RA3REVO_NO_F7"] = "1"

        print(f"\n================ [{sc['id']}] -> {run_dir.relative_to(REPO_ROOT)} ================")
        off_p: ParsedLog | None = None
        on_p: ParsedLog | None = None
        ver_p: ParsedLog | None = None

        if not verify_only:
            off_env = dict(base_env, RA3REVO_NO_MT="1")
            off_p = run_single_capture(
                env,
                save_path,
                run_dir / "off_profile.log",
                run_dir / "off_frames.csv",
                duration_sec=dur,
                warmup_sec=4,
                load_timeout_sec=args.load_timeout,
                extra_env=off_env,
                stage_label="1/3 F8=OFF",
            )
            on_p = run_single_capture(
                env,
                save_path,
                run_dir / "on_profile.log",
                run_dir / "on_frames.csv",
                duration_sec=dur,
                warmup_sec=4,
                load_timeout_sec=args.load_timeout,
                extra_env=base_env,
                stage_label="2/3 F8=ON ",
            )

        if verify_only or not getattr(args, "skip_verify", False):
            ver_env = dict(base_env, RA3REVO_VERIFY="1")
            ver_p = run_single_capture(
                env,
                save_path,
                run_dir / "verify_profile.log",
                run_dir / "verify_frames.csv",
                duration_sec=dur,
                warmup_sec=2,
                load_timeout_sec=args.load_timeout,
                extra_env=ver_env,
                stage_label="VERIFY=1" if verify_only else "3/3 VERIFY",
            )

        gate_ok = True
        gate_rows: list[dict[str, Any]] = []
        if ver_p is not None:
            gate_ok, gate_rows = evaluate_verify_gate(sc, ver_p)

        md = render_scorecard_md(sc, run_meta, off_p, on_p, ver_p, gate_rows)
        (run_dir / "scorecard.md").write_text(md, encoding="utf-8")
        summary = {
            "meta": run_meta,
            "off": off_p.__dict__ if off_p else None,
            "on": on_p.__dict__ if on_p else None,
            "verify": ver_p.__dict__ if ver_p else None,
            "gate_ok": gate_ok,
            "gate_rows": gate_rows,
        }
        (run_dir / "summary.json").write_text(json.dumps(summary, indent=2), encoding="utf-8")

        if off_p and on_p and off_p.avg_fps > 0:
            print(
                f"  [PERF] AvgFPS: {off_p.avg_fps:.2f} -> {on_p.avg_fps:.2f} ({on_p.avg_fps / off_p.avg_fps:.2f}x) "
                f"| FPU={on_p.fpu_cw or '-'} MXCSR={on_p.mxcsr or '-'} | Modules={on_p.reg_modules}"
            )
        if ver_p is not None:
            tag = "PASS" if gate_ok else "FAIL"
            print(
                f"  [{tag}] VERIFY: TotalChecks={ver_p.verify_total:,} Mismatches={ver_p.verify_mismatches} "
                f"Benign470={ver_p.verify_benign470:,} | FPU={ver_p.fpu_cw or '-'} Modules={ver_p.reg_modules}"
            )
            if not gate_ok:
                for r in gate_rows:
                    if r["status"] in ("FAIL", "UNCOVERED"):
                        print(f"         -> {r['status']:9s} {r['func']} (checks={r['checks']}, min={r['min_verify']})")
                overall_rc = 1
        print(f"  [Saved] {run_dir / 'scorecard.md'}")

    return overall_rc


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="RA3Revo Unified Benchmark & Determinism Verification CLI")
    p.add_argument("--game-dir", default=None, help="Override Red Alert 3 install directory")
    p.add_argument("--skudef", default=None, help="Override RA3_*_1.12.SkuDef path")
    p.add_argument("--maps-dir", default=None, help="Override user Maps directory (default: %%APPDATA%%\\Red Alert 3\\Maps)")

    sub = p.add_subparsers(dest="cmd", required=True)

    sp_doc = sub.add_parser("doctor", help="Check RA3 binary fingerprint, SkuDef, DLL, maps, and saves")
    sp_doc.set_defaults(func=cmd_doctor)

    sp_set = sub.add_parser("setup", help="Save benchmarks/local.json, generate missing maps, optionally build DLL")
    sp_set.add_argument("--build", action="store_true", help="Also build RA3RevoEngine.dll & ra3revo_inject.exe")
    sp_set.set_defaults(func=cmd_setup)

    sp_lst = sub.add_parser("list", help="List available scenarios from benchmarks/suite_manifest.json")
    sp_lst.set_defaults(func=cmd_list)

    sp_ver = sub.add_parser("verify", help="Run RA3REVO_VERIFY=1 0-mismatch determinism gate")
    sp_ver.add_argument("scenarios", nargs="*", help="Scenario IDs (e.g. M1_CollPileup M2_LightAI)")
    sp_ver.add_argument("--all", action="store_true", help="Run all vanilla scenarios")
    sp_ver.add_argument("--duration", type=int, default=14, help="Capture duration in seconds (default 14)")
    sp_ver.add_argument("--load-timeout", type=int, default=60, help="Timeout waiting for savegame load")
    sp_ver.add_argument("--no-f7", action="store_true", help="Disable F7 pathfind budget unlock")
    sp_ver.add_argument("--strict-maps", action="store_true", help="Fail instead of auto-generating missing maps")
    sp_ver.set_defaults(func=lambda a: _execute_scenarios(a, verify_only=True))

    sp_run = sub.add_parser("run", help="Run full OFF -> ON -> VERIFY=1 benchmark into isolated benchmarks/runs/")
    sp_run.add_argument("scenarios", nargs="*", help="Scenario IDs (e.g. M1_CollPileup M2_LightAI)")
    sp_run.add_argument("--all", action="store_true", help="Run all vanilla scenarios")
    sp_run.add_argument("--duration", type=int, default=14, help="Capture duration in seconds per stage (default 14)")
    sp_run.add_argument("--load-timeout", type=int, default=60, help="Timeout waiting for savegame load")
    sp_run.add_argument("--skip-verify", action="store_true", help="Skip stage 3 (RA3REVO_VERIFY=1)")
    sp_run.add_argument("--no-f7", action="store_true", help="Disable F7 pathfind budget unlock")
    sp_run.add_argument("--strict-maps", action="store_true", help="Fail instead of auto-generating missing maps")
    sp_run.set_defaults(func=lambda a: _execute_scenarios(a, verify_only=False))

    return p


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    try:
        return int(args.func(args))
    except ValueError as exc:
        print(f"[ERROR] {exc}", file=sys.stderr)
        return 2
    except KeyboardInterrupt:
        print("\n[ABORTED] Interrupted by user.", file=sys.stderr)
        return 130


if __name__ == "__main__":
    raise SystemExit(main())
