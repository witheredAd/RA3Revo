# RA3Revo Testing & Reproducible Benchmarking Guide

This guide explains how anyone can clone **RA3Revo** on a fresh Windows PC and run bit-exact determinism verification (`RA3REVO_VERIFY=1`) and A/B performance benchmarks with **zero hardcoded paths** and **strict per-run isolation**.

---

## 1. Prerequisites

- **OS**: Windows 10 / 11 (x64 or x86)
- **Game**: Command & Conquer: Red Alert 3 **1.12** (`ra3_1.12.game`, PE timestamp `0x4A53BB67`, `SizeOfImage = 0x0093B000` — Steam, EA App/Origin, or retail 1.12)
- **Python**: Python **3.8+** (standard library only — **zero `pip install` dependencies**)
- **Compiler** *(only if building from source)*: Visual Studio 2019/2022 or MSVC Build Tools (x86 C++ workload)

---

## 2. Directory Layout & Environment Isolation

```text
RA3Revo/
├── bench.py                      # Unified Python 3 test & benchmark CLI (stdlib only)
├── make_stress_map.py            # Generates custom benchmark maps from your local MapsMultiplayer.big
└── benchmarks/
    ├── suite_manifest.json       # Scenario manifest (required save, required map, per-hook gates)
    ├── saves/                    # Tracked reference .RA3Skirmish savegames (committed in git)
    │   ├── seed_origin_phase3.RA3Skirmish    # M1_CollPileup (chokepoint collision stress)
    │   ├── stress_seed_origin.RA3Skirmish    # M1b_HeavySpawn (continuous wave spawn stress)
    │   ├── m2_aibuild_seed.RA3Skirmish       # M2_LightAI (6-AI light-load regression guard)
    │   └── corona_pathxf_seed2.RA3Skirmish   # M4_CoronaReal (Corona Mod 3.259 + PathXF late-game)
    ├── local.json                # [gitignored] Machine-local RA3 paths (created by `bench.py setup`)
    └── runs/                     # [gitignored] Isolated per-run outputs (never pollutes repo root)
        └── <YYYYMMDD_HHMMSS>_<Scenario>_<mode>/
            ├── run_meta.json     # Exact git commit, CPU/OS, resolved paths, F7/F8 switches
            ├── off_profile.log / off_frames.csv
            ├── on_profile.log  / on_frames.csv
            ├── verify_profile.log
            ├── summary.json      # Machine-readable parsed metrics & gate results
            └── scorecard.md      # Human-readable Markdown scorecard
```

### How Path Differences Across Machines Are Handled

`bench.py` resolves your RA3 installation in strict priority order (no script edits needed):
1. **CLI flags**: `--game-dir`, `--skudef`, `--maps-dir`
2. **Local config file**: `benchmarks/local.json` *(gitignored, written by `python bench.py setup`)*
3. **Environment variables**: `RA3_DIR`, `RA3_SKUDEF`, `RA3_MAPS_DIR`
4. **Automatic discovery**: Windows Registry (`WOW6432Node` + native) → Steam `libraryfolders.vdf` → EA App / Origin default paths → common drives (`C:`–`F:`), plus automatic `RA3_*_1.12.SkuDef` selection.

### Why Benchmark Maps Are Not Committed (and How They Are Checked)

- **Savegames (`benchmarks/saves/*.RA3Skirmish`)** are committed directly in git so every tester runs the exact same starting tick and unit layout.
- **Custom benchmark maps** (`RA3Revo_StressBench`, `RA3Revo_M2_AIBuildFull`) are **gitignored** because they are derived from EA's retail `MapsMultiplayer.big`.
- Before launching the game, `bench.py` **checks that every scenario's `requiredMap` exists** in `%APPDATA%\Red Alert 3\Maps\<MapName>\<MapName>.map`:
  - For Vanilla scenarios, if a map is missing, `bench.py` automatically invokes `make_stress_map.py` using your local `MapsMultiplayer.big` (pass `--strict-maps` to fail instead of auto-generating).
  - For third-party mod scenarios (`M4_CoronaReal`), `bench.py` reports the exact missing map path before launching anything.

---

## 3. Quick Start (3 Commands)

### Step 1 — Detect Environment, Generate Maps & Build Engine
```powershell
python bench.py setup --build
```
If your game is in a non-standard portable folder:
```powershell
python bench.py setup --build --game-dir "E:\Games\Red Alert 3"
```
This writes your local paths to `benchmarks/local.json` (gitignored), generates `RA3Revo_StressBench` & `RA3Revo_M2_AIBuildFull` from your local `MapsMultiplayer.big`, and compiles `engine\RA3RevoEngine.dll` + `engine\ra3revo_inject.exe`.

### Step 2 — Run Preflight Health Check
```powershell
python bench.py doctor
```
Verifies:
- `ra3_1.12.game` PE fingerprint (`ImageBase=0x00400000`, `Timestamp=0x4A53BB67`, `SizeOfImage=0x0093B000`)
- Active `RA3_*_1.12.SkuDef` and `MapsMultiplayer.big`
- Compiled `RA3RevoEngine.dll` & `ra3revo_inject.exe`
- Readiness of every scenario's savegame and required map
- No conflicting running `ra3_1.12.game` process

### Step 3 — Run Determinism Verification & Benchmarks
```powershell
# Fast determinism gate (RA3REVO_VERIFY=1, exits non-zero if Mismatches > 0 or target hooks uncovered)
python bench.py verify M2_LightAI M1_CollPileup

# Full isolated OFF -> ON -> VERIFY=1 benchmark with Markdown + JSON scorecard
python bench.py run M1_CollPileup --duration 20

# Run all Vanilla scenarios in one command
python bench.py run --all
```

Every run writes its full artifacts exclusively inside `benchmarks/runs/<timestamp>_<scenario>/` and cleans temporary files from `engine/`.

---

## 4. Runtime Isolation Guarantees

- **Clean child environment**: `bench.py` strips any inherited `RA3REVO_*` variables from the host shell and injects only the exact stage flags (`RA3REVO_NO_MT=1`, `RA3REVO_VERIFY=1`, `RA3REVO_NO_F7=1`) into the child process.
- **Process lifecycle safety**: `bench.py` refuses to start if `ra3_1.12.game` is already running (never kills your own active game), and waits for the launched PID to fully exit between stages (`OFF` → `ON` → `VERIFY`) to prevent lock/race collisions.
- **Worker FPU verification**: `scorecard.md` records `FPU=0x007F MXCSR=0x1F80` and the count of registered optimization modules (`Modules=7`) directly from the live log.

---

## 5. Testing Corona Mod (`M4_CoronaReal`)

Because Corona Mod launches via `CoronaLauncher` with mod-specific `.skudef` files and third-party maps (`[COR]冈格尼尔1.4_PathXF`):
1. Ensure Corona Mod 3.259 and `[COR]冈格尼尔1.4_PathXF` are installed locally, and copy `benchmarks\saves\corona_pathxf_seed2.RA3Skirmish` into `%USERPROFILE%\Documents\Red Alert 3\SaveGames\`.
2. Create an empty flag file `engine\ra3revo_auto_abv.flag` (optionally containing the slice duration in seconds, e.g., `20`).
3. Launch Corona Mod, attach via `engine\run_profiler.bat`, and load `corona_pathxf_seed2`.
4. **Auto-ABV** automatically executes a symmetric 6-slice sandwich (`OFF#1 → ON#1 → OFF#2 → ON#2 → OFF#3 → VERIFY=1`), plays a chime when complete, and logs `[ABV-SANDWICH]` + `[VERIFY]` results to `engine\ra3revo_profile.log`.
5. Delete `engine\ra3revo_auto_abv.flag` when finished.
