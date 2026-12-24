<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Deterministic Multi-Core Engine & Toolkit for Red Alert 3" width="100%">
</p>

# RA3Revo

**Deterministic multi-core engine accelerator, real-time profiler, and `.map` toolkit for Command & Conquer: Red Alert 3 (`ra3_1.12.game`).**

Late-game Red Alert 3 (especially heavy PVE custom maps and Corona Mod) collapses to single-digit FPS on modern CPUs because the 2008 single-threaded engine spends >75% of every simulation tick inside collision callbacks, redundant `AIGroup` rebuilds, and cell-passability scans. **RA3Revo** eliminates that waste and offloads collision work across **5 CPU cores** while preserving **100% bit-exact simulation determinism**.

- **Up to `3.63×` faster** in 40k–60k collision-pair late-game battles (`6.5 → 23.7 FPS`)
- **100% bit-exact deterministic (`F8`)** — verified across **10,468,461** live shadow checks with **0 mismatches**
- **Compatible with Vanilla 1.12 & Corona Mod** (`RA3LuaBridge.dll` / `EnhancerCorona.dll`)
- **Non-invasive** — runtime DLL injection with clean unload and built-in crash diagnostics

> [!WARNING]
> **Offline & Private LAN Only.** Do **not** inject `RA3RevoEngine.dll` into public RA3BattleNet online rooms.
> See [Multiplayer & Determinism Rules](#multiplayer--determinism-rules) before playing LAN.

---

## Performance at a Glance

Same-session foreground benchmarks on `ra3_1.12.game` (zero profiler X-Ray overhead):

| Stress Savegame | Load | Pure Vanilla | RA3Revo Phase 4 (`F7+F8`) | Speedup |
|---|---|---:|---:|---:|
| `stress_seed_origin.RA3Skirmish` | ~7.5k modules, ~42k collision pairs | `6.52 FPS` | **`23.67 FPS`** | **`3.63×`** |
| `seed_origin_phase3.RA3Skirmish` | ~7.0k modules, ~57k collision pairs | `9.87 FPS` | **`22.29 FPS`** | **`2.26×`** |

> Full 4-way breakdowns (`Vanilla` vs `F7-only` vs `Phase 3` vs `Phase 4`), subsystem timings, and reproduction scripts are in **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)**.

---

## Quick Start

### 1. Build (Windows, MSVC 2022 x86)
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
```
This builds `engine\RA3RevoEngine.dll` and `engine\ra3revo_inject.exe`.

### 2. Run
1. Launch **Red Alert 3 1.12** (Vanilla or via Corona Launcher).
2. Double-click **`engine\run_profiler.bat`** (auto-attaches to `ra3_1.12.game` and streams live metrics to `engine\ra3revo_profile.log`).

### 3. Live Hotkeys

| Hotkey | Default | What It Does | Behavior-Equivalent? |
|---|:-:|---|:-:|
| **`F8`** | **ON** | **Deterministic 5-Core Collision + Zero-Waste Engine** (5-core Stage 1/3 collision, `AIGroup` reuse, `0x69D240` passability short-circuit, SSE2 `Team::update`) | **Yes (100% bit-exact)** |
| **`F7`** | **ON** | **Pathfind Budget Unlock** (`maxCellsPerFrame: 2000 → 16000`, `Q2_RepathCap: 2 → 32`) to stop large armies from stalling when repathing | **No (changes repath cap)** |
| **`F9`** | **OFF** | Pin main thread to Core 0 (leave OFF on laptops to avoid thermal/STAPM throttling) | **Yes** |

### Multiplayer & Determinism Rules

- **`F8` (Multi-Core Engine)** is strictly equivalent to vanilla simulation down to object memory, `PosHash`, and `TheAI->m_nextGroupID`.
- **`F7` (Pathfind Unlock)** intentionally raises RA3's per-tick pathfinding budget so units do not freeze in massive armies. **In private LAN games, all peers must use the same `F7` state** (either all ON, or all OFF via `F7` / `RA3REVO_NO_F7=1`).

---

## Documentation

| Document | Audience | Contents |
|---|---|---|
| **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** | Engine modders & reviewers | Reverse-engineered hooks, 5-core collision pipeline, `AIGroup`/`0x69D240` equivalence proofs, thread-safety & determinism audit |
| **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)** | Developers & testers | Full 4-way benchmark tables, automated determinism self-test (`test_determinism.ps1`), toggle stress-testing, and `bench_auto.ps1` usage |
| **[docs/MAP_TOOLKIT.md](docs/MAP_TOOLKIT.md)** | Map makers | `.map` RefPack I/O (`ra3_map_io.py`), Lua 4.0 map patcher (`patch_map.py`), and stress map generator (`make_stress_map.py`) |

---

## Repository Layout

```text
RA3Revo/
├── engine/              # Native x86 C++ DLL, injector, build & test scripts
│   ├── RA3RevoEngine.cpp    # Core hooks, 5-core collision, shadow verifier, VEH logger
│   ├── ra3_offsets.h        # Verified ra3_1.12.game vtable/call-site offsets
│   ├── thread_pool.h        # C6-friendly WaitOnAddress worker pool
│   ├── test_determinism.ps1 # Automated live byte-exact shadow determinism self-test
│   └── bench_auto.ps1       # Automated A/B benchmark runner & analyzer
├── docs/                # Deep-dive architecture, benchmarks, and map toolkit docs
├── lua_patches/         # Experimental Lua 4.0 PVE map scripts
├── benchmarks/          # Reference stress savegames & archived telemetry
├── ra3_map_io.py        # Lossless RA3 .map RefPack / CkMp chunk I/O
├── patch_map.py         # CLI Lua script injector for .map files
└── make_stress_map.py   # Native-script 6-player stress-test map generator
```
