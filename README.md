<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Deterministic Multi-Core Engine & Profiler for Red Alert 3" width="100%">
</p>

<p align="center">
  <b>English</b> · <a href="README.zh-CN.md">简体中文</a>
</p>

# RA3Revo

**Deterministic multi-core engine accelerator and real-time profiler for Command & Conquer: Red Alert 3 (1.12).**

**RA3Revo** eliminates redundant per-tick calculations in the 2008 single-threaded SAGE engine — including O(N²) `AIGroup` rebuilds, repetitive cell-passability and build-grid scans, flag-transition checks, duplicate AI composition walks, and empty-space target polling — and offloads heavy collision narrow-phase, AI pre-evaluation, and tactical targeting across **5 CPU cores** while preserving **100% bit-exact simulation determinism**.

- **Real-match dispersed late-game (`Corona Mod 3.259 + PathXF`, ~16.6k modules / ~3,000 units / ~950 collision pairs — primary real-world reference)**:
  - **Cumulative vs Vanilla (`F8=OFF → v0.1.5`)**: **`+4.2%` Avg FPS** (`23.59 → 24.57 FPS`, `84.81 → 81.40 ms/tick`), **`+46.1%` single-frame ~1% Low FPS** (`9.25 → 13.51 FPS`), and **`+82.2%` worst-frame 0.1% Low FPS** (`5.79 → 10.55 FPS`, logic spike `166.2 → 88.0 ms`, `TheAI` spike `101.1 → 35.9 ms`)
  - **Incremental `v0.1.3` over `v0.1.2`**: **`+2.4%` additional Avg FPS** (`1.018× → 1.042×`), **`+14.6%` higher ~1% Low FPS** (`11.79 → 13.51 FPS`, `-10.6 ms` average worst-frame spike)
- **Synthetic chokepoint collision-jam stress tests (Vanilla 1.12, ~42k–57k overlapping jammed pairs — collision-pruning upper bound only, NOT representative of open-map gameplay)**: **`2.50× – 3.69×` Avg FPS** (`seed_origin_phase3` / `stress_seed_origin` artificially jam ground vehicles in narrow chokepoints, magnifying collision savings far beyond normal matches)
- **100% bit-exact deterministic engine acceleration (`F8`)** — verified across **30M+** cumulative live shadow checks across Vanilla and Corona Mod with **0 mismatches**, with cross-machine P2P Lockstep x87 FPU (`0x007F`) + SSE `MXCSR` worker sync and Main-Thread lazy-cache pre-warming (`v0.1.4`)
- **Compatible with Vanilla 1.12, Corona Mod, and RA3BattleNet** — verified zero-conflict alongside Corona Mod 3.259 (`RA3LuaBridge.dll`, `EnhancerCorona.dll`) and RA3BattleNet (`NativeDll.dll`, including 8-player maps & Faction Expansion)
- **Non-invasive** — runtime loader with clean unload and built-in crash diagnostics

> [!WARNING]
> **Multiplayer Lockstep Notice:** Red Alert 3 uses peer-to-peer **deterministic lockstep** (no authoritative host). In multiplayer matches, all players must load RA3Revo together — see [Live Hotkeys & Multiplayer Lockstep](#live-hotkeys--multiplayer-lockstep).

---

## Performance at a Glance

| Scenario | Workload Profile | Avg FPS (`OFF → ON`) | ~1% Low / 0.1% Low FPS (`OFF → ON`) | Peak Logic Spike (`OFF → ON`) |
|---|---|---:|---:|---:|
| **Corona Mod 3.259 + PathXF** (`corona_pathxf_seed2`) | Real dispersed 8P late-game · ~16.6k modules · ~950 pairs | `23.59 → 24.57` (**`+4.2%`**) | **`9.25 → 13.51`** (**`+46.1%`**)<br>`5.79 → 10.55` (**`+82.2%`**) | `166.2 → 88.0 ms` (`-47%`)<br>`TheAI`: `101.1 → 35.9 ms` (`2.82×`) |
| **Chokepoint Army Stress** (`seed_origin_phase3`) | High-density collision benchmark · ~6.7k modules · ~57k pairs | `9.08 → 22.73` (**`2.50×`**) | **`4.99 → 16.10`** (**`3.23×`**)<br>2s P10: `7.58 → 21.61` (**`2.85×`**) | `303.2 → 168.1 ms`<br>2s avg peak: `204.2 → 81.8 ms` |
| **Heavy Spawn Army Stress** (`stress_seed_origin`) | High-density collision benchmark · ~7.5k modules · ~42k pairs | `6.52 → 24.03` (**`3.69×`**) | 2s P10: `5.67 → 22.30` (**`3.93×`**) | — |
| **Light-Load AI Guard** (`m2_aibuild_seed`) | 6-AI base building at 30 FPS cap · ~2.6k modules | `30.04 → 30.04` (**`1.00×`**) | `30.18 → 30.0+` (**`1.00×`**) | Zero light-load regression |

### Incremental Contribution by Release (Per-Function Normalized Breakdown)

Normalized to the `v0.1.3` baselines using measured per-function speedups (`OFF → v0.1.0 → v0.1.1 → v0.1.2 → v0.1.3`), so each release's incremental contribution is separated from prior versions:

| Release | New / Upgraded Engine Layers | Corona Late-Game (`corona_pathxf_seed2`, `84.8 ms/tick` base) | `M1` Pileup Stress (`seed_origin_phase3`, `220.3 ms/tick` base) |
|---|---|---|---|
| **`v0.1.0`** | 5-core Collision Stage 1/3 + `Squad70CAC0` + `Path_69C160/690680` + `Team::update` | `-0.40 ms/tick` (**8%** of tracked reduction) | **`-118.5 ms/tick`** (**~90%** of total reduction; main pileup breakthrough) |
| **`v0.1.1`** | 5-core `AIStrat_Target` + lock-free `AIBld_Score` composition cache | `-0.54 ms/tick` (**11%** of tracked reduction) | `-5.43 ms/tick` (**~4.1%**) |
| **`v0.1.2`** | `BuildGrid` static mask + `FlagDiff` + `LocomPick` + `NuggetEvt` + `HasObj`/`PwrAdv` v1 | **`-3.57 ms/tick`** (**72%** of tracked reduction; ~1% Low `9.21 → 11.79 FPS`) | `-0.32 ms/tick` (**~0.2%**) |
| **`v0.1.3`** | 5-core `TheAI` pre-pass + `BuildGrid` `Cb_C5F100` early-stop + `AIStrat_Cent` + `AIHasObj` v2 + implicit QuadTree `TgtFind`/`TgtSupp`/`AIMicro_Sensor` | **`-0.45 ms/tick`** tracked (**9%**) and **`-10.6 ms` worst-frame spike** (`~1% Low` `11.79 → 13.51 FPS`, **`+14.6%` over `v0.1.2`**; Avg FPS `+2.4%` over `v0.1.2`) | **`-1.31 ms/tick`** net (`TgtFind` `-1.25 ms`, `AI` pre-pass `-0.39 ms`, pool wall `+0.33 ms`; `21.24 → 22.73 FPS`) |
| **`v0.1.4`** | **Cross-Machine P2P Lockstep Hotfix**: worker x87 FPU CW (`0x007F`) + `MXCSR` sync, Main-Thread `[obj+0x48]` bit 0/1/2 pre-warm (`0x7E2920`/`0x7DF6D0`/`0x7E2A90`), phase-boundary `g_updModStep` guard | Determinism hotfix (eliminates cross-CPU 1-ULP & lazy-cache OOS) | Superseded by `v0.1.5` (fixed UAF in pre-warm loop) |
| **`v0.1.5`** | **UAF Crash Hotfix + Modular Engine & `bench.py`**: fixed `v0.1.4` stale `g_objMeta.obj` UAF on unit death; split engine into 11 modules (`engine/src/`) + `OptRegistry` + `CMakeLists.txt` + isolated Python `bench.py` | Zero perf regression; full P2P lockstep safety | `9.12M` live checks (`M1` `2.65×`, `M2` `1.01×`), `0` crashes, `0` mismatches |

### Per-Function Optimization Speedup

| Target Subsystem / Function | Release | Optimization | Measured Impact | Speedup |
|---|:-:|---|---|---:|
| `CollisionManager` Stage 3 (`0x009980E0` / `0x007B78D0` / `0x007A34E0`) | `0.1.0` | 5-core narrow-phase + `ObjCollMeta` pre-pass + dead-module/crush/AI pre-filter + exact-order commit | `127.9 → 21.1 ms/tick` (`M1`)<br>`1.51 → 1.17 ms/tick` (Corona) | **`6.05× – 10.0×`** (`M1`)<br>**`1.29×`** (Corona) |
| `CollisionManager` Stage 1 Reset (`0x00998010`) | `0.1.0` | 5-core disjoint bucket reset + exact-order dead-node unlink | `3.37 → 0.80 ms/tick` (`M1`) | **`4.24× – 5.4×`** |
| `SquadGroup` rebuild (`0x0070CAC0`) | `0.1.0` | Per-tick `Team` `AIGroup` reuse with exact `m_nextGroupID` parity | `4.72 → 0.17 µs/call` (`M1`) | **`27.8× – 52×`** |
| `isGoalCellPassable` (`0x0069D240`) | `0.1.0` | Early-exit + per-unit dedup (`0x690680`) + `0x69C160` short-circuit | `Path_690680`: `3.79 → 0.42 µs` (`9.0×` call / `40.7×` tick) | **`2.7× – 40.7×`** |
| `Team::update` (`0x00842D90`) | `0.1.0` | 2×128-bit SSE2 zero-condition fast-skip | `0.21 → 0.04 µs/call` (`99%+` fast-skipped) | **`4.0× – 5.25×`** |
| `AIStrategyMgr` targeting (`0x008C8E60` / `0x0089BF30`) | `0.1.1` | Per-tick shared `ZoneCandCache` + distance-first pruning + 5-core squad target search | `92.5 → 22.3 µs/call` (`M1`) | **`4.16× – 10.4×`** |
| `BuildGrid` placement scan (`0x004E7950`) | `0.1.2 → 0.1.3` | Static terrain/cliff passability cache + same-tick memo + **`Cb_C5F100` early-stop (`0.1.3`)** | `13.39 → 4.51 ms/call` (`43.35 → 11.61 ms` max on Corona) | **`2.97×`** (`+12%` vs `0.1.2`) |
| `FlagDiff` state-event check (`0x006EF5A0`) | `0.1.2` | SSE2 88-byte direct flag compare + per-template Lua flag-event listener cache | `0.42 → 0.09 µs/call` (Corona, ~2,920 calls/tick) | **`4.67×`** |
| `Locomotor` surface pick (`0x0073ABC0`) | `0.1.2` | Exact mathematical single-locomotor no-op short-circuit | `0.09 → 0.04 µs/call` (~83%–87% hit rate) | **`2.25× – 2.33×`** |
| `LuaEventNugget` range filter (`0x00726740`) | `0.1.2` | Inline `LuaListenerFilter` inside QuadTree query before vector push & distance sort | Rejects **82%–87%** of non-listening candidates upfront | **`82%–87%` filtered** |
| `AIBuildMgr` heuristics (`0x008939C0` / `0x0089B9F0` / `0x0089AE70`) | `0.1.1 → 0.1.3` | **5-core `TheAI` pre-pass + value-keyed `0x0F` memo (`0.1.3`)** shared across all AI players | `HasObj`: `47.1 → 3.56 µs` (Corona), `39.9 → 1.29 µs` (`M1`)<br>`Score`: **`2.07×–3.14×`** · `PwrAdv`: **`2.77×–2.85×`** | **`13.2× – 30.9×`** (`HasObj`)<br>**`2.1× – 3.1×`** (`Score`/`Pwr`) |
| `AIStrat_Cent` army centroid (`0x0089D590`) | **`0.1.3`** | Lock-free army centroid from 5-core `PlayerCompSnap` with exact x87 `fdivrp` parity | `13.12 → 0.67 µs` (Corona) · `26.75 → 0.74 µs` (`M1`) | **`19.6× – 36.2×`** |
| `TgtFind` / `TgtSupp` broadphase (`0x00836A80` / `0x00835770` / `0x00835930`) | **`0.1.3`** | Implicit per-player QuadTree empty-space check + intra-module Triangle-Inequality disk cache + inline HP check | `2.15 → 1.32 µs` (`M2`), `2.57 → 1.82 µs` (`M1`), `4.04 → 3.92 µs` (Corona) | **`1.03× – 1.63×`** |
| `AIMicro_Sensor` squad radar (`0x008C6780`) | **`0.1.3`** | 3-regime adaptive: squad bounding-disk skip / zero-alloc direct gather / 5-core parallel gather | `42.02 → 34.96 µs` (Corona) · `23.65 → 23.22 µs` (`M1`) | **`1.02× – 1.20×`** |

> Full multi-map scorecards, symmetric sandwich logs, and reproduction scripts (`engine/eval_suite.ps1`) are in **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)**.

---

## Quick Start

### Option A: Download Prebuilt Release (Recommended)
1. Download the latest `RA3Revo-*-win-x86.zip` from **[GitHub Releases](https://github.com/witheredAd/RA3Revo/releases)** (built automatically from public source by GitHub Actions, with `SHA256SUMS.txt`; ready to run with no extra runtime required).
2. Extract and double-click **`run_profiler.bat`** — you can start it **either before or after** launching Red Alert 3 1.12 (Vanilla, Corona Launcher, or **RA3BattleNet**); it automatically waits for and attaches to the game process, streaming live metrics to `ra3revo_profile.log`.

> Note: Because the runtime loader is unsigned, Windows Defender or antivirus software may flag it as a false positive. Verify integrity via `SHA256SUMS.txt` or build from source below.

### Option B: Build from Source (Windows, MSVC 2022/2019 x86)
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
```
Outputs `engine\RA3RevoEngine.dll` and `engine\ra3revo_inject.exe`, then double-click **`engine\run_profiler.bat`** (before or after starting the game).

### Live Hotkeys & Multiplayer Lockstep

| Hotkey | Default | What It Does | Behavior-Equivalent? |
|---|:-:|---|:-:|
| **`F8`** | **ON** | **Deterministic Multi-Core Engine** (5-core collision/AI + bit-exact engine optimizations) | **Yes (100% bit-exact)** |
| **`F7`** | **ON** | **Pathfind Budget Unlock** (raises per-tick pathfinding & repath capacity so large armies stop stalling) | **No (changes repath budget)** |
| **`F9`** | **OFF** | **Core-0 Exclusive Affinity** for the main thread (optional) | **Yes** |

**Multiplayer Lockstep Notes** (Red Alert 3 uses peer-to-peer **deterministic lockstep** with no authoritative host):
- **`F7` (`Pathfind Budget Unlock`) changes game behavior**: all players in the match **must use the exact same `F7` state** (all ON or all OFF, and do not toggle `F7` mid-match), otherwise the match will **desync (Out of Sync)**.
- **`F8` (Deterministic Multi-Core Engine) is strongly recommended for all peers**: even though `F8` is 100% bit-exact and will not cause desync on its own, lockstep waits on every logic tick until **every peer finishes computing the frame** — so if only one player enables `F8`, the match speed is still bottlenecked by the slower peer.

---

## Documentation

| Document | Audience | Contents |
|---|---|---|
| **[docs/TESTING.md](docs/TESTING.md)** | Testers & contributors | Zero-hardcoded-path setup (`python bench.py setup/doctor/verify/run`), isolated `benchmarks/runs/`, map generation, and Corona Auto-ABV |
| **[docs/CONTRIBUTING.md](docs/CONTRIBUTING.md)** | Engine developers | Modular `engine/src/` layout, MSVC/CMake build instructions, and step-by-step `OptRegistry` (`RA3REVO_REGISTER_OPT`) hook interface |
| **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** | Engine modders & reviewers | Reverse-engineered hooks, 5-core collision & AI pipelines, equivalence proofs, RA3BattleNet/Corona compatibility, and P2P determinism audit |
| **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)** | Developers & testers | Multi-map per-function scorecards, Corona symmetric sandwich results, and historical progression logs |

---

## Repository Layout

```text
RA3Revo/
├── bench.py                 # Unified Python 3 test & benchmark CLI (setup / doctor / verify / run)
├── make_stress_map.py       # Native-script 6-player benchmark map generator
├── ra3_map_io.py            # Lossless RA3 .map RefPack / CkMp chunk I/O
├── engine/                  # Modular Win32 x86 C++ DLL, loader & build files
│   ├── build.ps1                # Parallel /MP MSVC x86 build (auto-discovers src/*.cpp)
│   ├── CMakeLists.txt           # Standard CMake Win32 x86 build
│   ├── ra3_offsets.h            # Verified Red Alert 3 1.12 vtable/call-site offsets
│   ├── thread_pool.h            # C6-friendly WaitOnAddress worker pool + x87/MXCSR sync
│   ├── ra3revo_inject.cpp       # Standalone runtime DLL injector
│   └── src/
│       ├── opt_registry.h/.cpp      # PatchContext + OptModuleDesc + RA3REVO_REGISTER_OPT
│       ├── engine_core.h/.cpp       # Timers, telemetry, reversible patcher, VEH crash logger
│       ├── dll_main.cpp             # Binary check, lifecycle hooks, DllMain
│       ├── profiler_xray.h/.cpp     # Profiler hooks, RA3REVO_XRAY=1 probes, Auto-ABV
│       ├── opt_collision.cpp        # 5-core Collision Stage 1/3 + ObjCollMeta
│       ├── opt_pathfind.cpp         # Team SSE2 + Squad 0x70CAC0 + Pathfind 0x69C160/0x690680
│       ├── opt_ai_strategy.cpp      # 5-core AIStrat_Target + lock-free AIStrat_Cent
│       ├── opt_ai_build.cpp         # 5-core TheAI pre-pass + Score/PwrAdv/HasObj
│       ├── opt_build_grid.cpp       # 4-layer 5-core BuildGrid + Cb_C5F100 early-stop
│       ├── opt_unit_events.cpp      # FlagDiff + LocomPick + LuaEventNugget filter
│       └── opt_spatial_target.cpp   # Implicit QuadTree broadphase + AIMicro_Sensor
├── benchmarks/
│   ├── suite_manifest.json      # Per-scenario targets, required maps & coverage gates
│   ├── saves/                   # Tracked reference .RA3Skirmish benchmark savegames
│   └── runs/                    # [gitignored] Isolated per-run logs, CSVs & scorecards
└── docs/                    # Testing, contributing, architecture & benchmark guides
```
