<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Deterministic Multi-Core Engine & Profiler for Red Alert 3" width="100%">
</p>

<p align="center">
  <b>English</b> · <a href="README.zh-CN.md">简体中文</a>
</p>

# RA3Revo

**Deterministic multi-core engine accelerator and real-time profiler for Command & Conquer: Red Alert 3 (1.12).**

**RA3Revo** eliminates redundant per-tick calculations in the 2008 single-threaded SAGE engine — including O(N²) `AIGroup` rebuilds, repetitive cell-passability and build-grid scans, flag-transition checks, and duplicate AI composition walks — and offloads heavy collision narrow-phase and AI tactical targeting across **5 CPU cores** while preserving **100% bit-exact simulation determinism**.

- **Real-match dispersed late-game (`Corona Mod 3.259 + PathXF`, ~16.6k modules / ~3,000 units)**: **`+1.8% – +2.3%` whole-frame throughput** (`93.2 → 91.1 ms/tick`), **`2.65×` lower AI build-placement frame spikes** (`37.7 → 11.4 ms`), and **`1.98×` combined speedup** across the 14 targeted engine functions
- **High-density army collision stress benchmarks (Vanilla 1.12, ~6.6k–7.5k modules / 42k–57k pairs)**: **`2.54× – 3.69×` whole-frame FPS** (`8.36 → 21.24 FPS` on `seed_origin_phase3`; `6.52 → 24.03 FPS` on `stress_seed_origin`), with **`6.3× – 10.0×` faster** collision narrow-phase and **`2.40×` faster** Skirmish AI (`TheAI::update`)
- **100% bit-exact deterministic engine acceleration (`F8`)** — verified across **15M+** cumulative live shadow checks across Vanilla and Corona Mod with **0 mismatches**
- **Compatible with Vanilla 1.12, Corona Mod, and RA3BattleNet** — verified zero-conflict alongside Corona Mod 3.259 and RA3BattleNet (`NativeDll.dll`, including 8-player maps & Faction Expansion)
- **Non-invasive** — runtime loader with clean unload and built-in crash diagnostics

> [!WARNING]
> **Multiplayer Lockstep Notice:** Red Alert 3 uses peer-to-peer **deterministic lockstep** (no authoritative host). In multiplayer matches, all players must load RA3Revo together — see [Live Hotkeys & Multiplayer Lockstep](#live-hotkeys--multiplayer-lockstep).

---

## Performance at a Glance

| Scenario | Workload Profile | Baseline (`F8=OFF`) | With RA3Revo (`F8=ON`) | Measured Result |
|---|---|---:|---:|---:|
| **Corona Mod 3.259 + PathXF** (`corona_pathxf_seed2`) | Real dispersed 8P late-game · ~16.6k modules · ~950 pairs | `21.52 FPS` (`93.17 ms/tick`) | **`21.90 FPS`** (`91.07 ms/tick`) | **`+2.3%` tick speed** · **Build spike `37.7 → 11.4 ms` (`2.65×`)** |
| **Chokepoint Army Stress** (`seed_origin_phase3`) | High-density collision benchmark · ~6.7k modules · ~57k pairs | `8.36 FPS` | **`21.24 FPS`** | **`2.54×`** |
| **Heavy Spawn Army Stress** (`stress_seed_origin`) | High-density collision benchmark · ~7.5k modules · ~42k pairs | `6.52 FPS` | **`24.03 FPS`** | **`3.69×`** |
| **Light-Load AI Guard** (`m2_aibuild_seed`) | 6-AI base building at 30 FPS cap · ~2.6k modules | `30.26 FPS` | **`30.29 FPS`** | **`1.00×` (zero light-load overhead)** |

### Per-Function Optimization Speedup

| Target Subsystem / Function | Optimization | Measured Impact | Speedup |
|---|---|---|---:|
| `CollisionManager` Stage 3 (`0x009980E0` / `0x007B78D0` / `0x007A34E0`) | 5-core narrow-phase + per-unit `ObjCollMeta` pre-pass + dead-module/crush/AI pre-filter + exact-order commit | `147.0 → 23.3 ms/tick` (`M1` stress)<br>`1.86 → 1.32 ms/tick` (Corona dispersed) | **`6.3× – 10.0×`** (stress)<br>**`1.41×`** (dispersed) |
| `CollisionManager` Stage 1 Reset (`0x00998010`) | 5-core disjoint bucket reset + exact-order dead-node unlink | `3.66 → 0.79 ms/tick` (`M1` stress) | **`4.6× – 5.4×`** |
| `BuildGrid` placement scan (`0x004E7950`) | Cached static terrain/cliff passability mask + fast byte-mask rejection + same-tick memo | `11.91 → 4.49 ms/call` (`37.7 → 11.4 ms` max spike on Corona) | **`2.42× – 2.65×`** |
| `FlagDiff` state-event check (`0x006EF5A0`) | SSE2 88-byte direct flag compare + per-template Lua flag-event listener cache | `0.47 → 0.11 µs/call` (Corona, ~2,920 calls/tick) | **`4.3× – 6.0×`** |
| `Locomotor` surface pick (`0x0073ABC0`) | Exact mathematical single-locomotor no-op short-circuit | `0.11 → 0.05 µs/call` (~83%–87% hit rate) | **`2.2× – 2.6×`** |
| `LuaEventNugget` range filter (`0x00726740`) | Inline `LuaListenerFilter` inside QuadTree query before vector push & distance sort | Rejects **82%–86%** of non-listening candidate objects upfront | **`82%–86%` filtered** |
| `SquadGroup` rebuild (`0x0070CAC0`) | Per-tick `Team` `AIGroup` reuse with exact `m_nextGroupID` parity | `3.78 → 0.17 µs/call` on active squad movement | **`22× – 52×`** |
| `isGoalCellPassable` (`0x0069D240`) | Early-exit + per-unit dedup (`0x690680`) + `0x69C160` short-circuit | `Path_690680`: `4.15 → 0.48 µs` (`8.6×`–`27×`) | **`2.7× – 13×`** |
| `AIStrategyMgr` targeting (`0x008C8E60` / `0x0089BF30`) | Per-tick shared `ZoneCandCache` + distance-first pruning + 5-core squad target search | `95.4 → 23.2 µs/call` (`M1` stress) | **`4.1× – 10.4×`** |
| `AIBuildMgr` heuristics (`0x008939C0` / `0x0089B9F0` / `0x0089AE70`) | Shared lock-free enemy composition cache + O(1) `AIHasObj` / `AIPwrAdv` lookups | `124.7 → 62.4 µs` (`Score`), `51.4 → 23.4 µs` (`HasObj`), `44.6 → 20.0 µs` (`PwrAdv`) | **`2.0× – 2.3×`** |
| `Team::update` (`0x00842D90`) | 2×128-bit SSE2 zero-condition fast-skip | `0.21 → 0.04 µs/call` (`99%+` fast-skipped) | **`4.0× – 5.2×`** |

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
| **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** | Engine modders & reviewers | Reverse-engineered hooks, 5-core collision & AI pipelines, equivalence proofs, RA3BattleNet/Corona compatibility, and determinism audit |
| **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)** | Developers & testers | Multi-map per-function scorecards, Corona symmetric sandwich results, `eval_suite.ps1`, `test_determinism.ps1`, and stress-map generator |

---

## Repository Layout

```text
RA3Revo/
├── engine/              # Native x86 C++ DLL, loader, build & evaluation scripts
│   ├── RA3RevoEngine.cpp    # Core hooks, 5-core collision/AI, shadow verifier, Auto-ABV
│   ├── ra3_offsets.h        # Verified Red Alert 3 1.12 vtable/call-site offsets
│   ├── thread_pool.h        # C6-friendly WaitOnAddress worker pool
│   ├── eval_suite.ps1       # Multi-map per-function benchmark & coverage-gated verifier
│   ├── test_determinism.ps1 # Automated live byte-exact shadow determinism self-test
│   └── bench_auto.ps1       # Automated A/B benchmark runner & analyzer
├── docs/                # Deep-dive architecture & benchmark docs
├── benchmarks/          # Suite manifest, reference stress savegames & archived telemetry
├── make_stress_map.py   # Native-script 6-player stress-test map generator
└── ra3_map_io.py        # Lossless RA3 .map RefPack / CkMp chunk I/O
```
