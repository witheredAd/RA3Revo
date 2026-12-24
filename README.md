<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Deterministic Multi-Core Engine & Profiler for Red Alert 3" width="100%">
</p>

<p align="center">
  <b>English</b> · <a href="README.zh-CN.md">简体中文</a>
</p>

# RA3Revo

**Deterministic multi-core engine accelerator and real-time profiler for Command & Conquer: Red Alert 3 (1.12).**

Late-game Red Alert 3 (especially heavy PVE custom maps, 8-player matches, and Corona Mod) collapses to single-digit FPS on modern CPUs because the 2008 single-threaded engine spends >75% of every simulation tick inside redundant collision callbacks, O(N²) `AIGroup` rebuilds, cell-passability scans, and repetitive AI target/composition loops. **RA3Revo** eliminates that waste and offloads collision and AI targeting work across **5 CPU cores** while preserving **100% bit-exact simulation determinism**.

- **Up to `3.69×` higher FPS** (`6.5 → 24.0 FPS`), **`5–10×` faster** collision & unit-update hotspots, and **`2.4×` faster** Skirmish AI (`TheAI::update`)
- **100% bit-exact deterministic engine acceleration** — verified across **11,893,323** live shadow checks with **0 mismatches**
- **Compatible with Vanilla 1.12, Corona Mod, and RA3BattleNet** — verified zero-conflict alongside Corona Mod and RA3BattleNet (including 8-player maps & Faction Expansion)
- **Non-invasive** — runtime loader with clean unload and built-in crash diagnostics

> [!WARNING]
> **Multiplayer Lockstep Notice:** Red Alert 3 uses peer-to-peer **deterministic lockstep** (no authoritative host). In multiplayer matches, all players must load RA3Revo together — see [Live Hotkeys & Multiplayer Lockstep](#live-hotkeys--multiplayer-lockstep).

---

## Performance at a Glance

> **`6.5 → 24.0 FPS` (`3.69×`)** · **Collision Stage 3: `10.0×` faster** · **Unit AI: `6.2×` faster** · **Skirmish AI: `2.4×` faster** · **`11.89M` live checks, `0` mismatches**

| Scenario | Battlefield Load | Baseline | With RA3Revo | Speedup |
|---|---|---:|---:|---:|
| `stress_seed_origin` (Vanilla 1.12) | ~7.5k modules · ~42k pairs | `6.52 FPS` | **`24.03 FPS`** | **`3.69×`** |
| `seed_origin_phase3` (Vanilla 1.12) | ~7.0k modules · ~57k pairs | `9.87 FPS` | **`22.70 FPS`** | **`2.30×`** |
| Live RA3BattleNet Match (Extreme Late-Game) | ~13.7k modules · ~39k pairs | `3.60 FPS` (Off) | **`7.70 FPS`** (On) | **`2.14×`** |

### Per-Function Optimization Speedup

| Target Subsystem / Function | Optimization | Measured Impact | Speedup |
|---|---|---|---:|
| `CollisionManager` Stage 3 (`0x009980E0` / `0x007B78D0` / `0x007A34E0`) | 5-core narrow-phase + per-unit `ObjCollMeta` pre-pass + dead-module/crush/AI pre-filter + exact-order commit | `149.7 → 15.0 ms/tick` (7.5k mods)<br>`156.0 → 30.6 ms/tick` (13.7k mods) | **`5.1× – 10.0×`** |
| `CollisionManager` Stage 1 Reset (`0x00998010`) | 5-core disjoint bucket reset + exact-order dead-node unlink | `3.71 → 0.69 ms/tick` | **`5.4×`** |
| `AIUpdateInterface::update` (`0x007D9F10`) *(total)* | Combined `AIGroup` reuse + `0x69D240` passability acceleration | `51.8 → 8.4 µs/call` (13.7k mods)<br>`29.0 → 6.3 µs/call` (7.5k mods) | **`4.6× – 6.2×`** |
| ↳ `SquadGroup` rebuild (`0x0070CAC0`) | Per-tick `Team` `AIGroup` reuse with exact `m_nextGroupID` parity | Eliminates O(N²) heap thrash (`99.7%` hit rate) | **`52×`** |
| ↳ `isGoalCellPassable` (`0x0069D240`) | Early-exit + per-unit dedup (`0x690680`) + `0x69C160` short-circuit | Skips ~85% of redundant grid & building scans | **`4× – 13×`** |
| `TheAI::update` (`0x007EF530`) *(Skirmish AI total)* | 5-core tactical targeting + lock-free shared enemy composition caches | `11.88 → 4.95 ms/tick` (`seed_origin_phase3`) | **`2.40×`** |
| ↳ `AIStrategyMgr` targeting (`0x008C8E60` / `0x0089BF30`) | Per-tick shared `ZoneCandCache` + distance-first pruning + 5-core squad target search | `1.754 → 0.583 ms/AI` (`191.7 → 18.5 µs/call`) | **`3.0×` (`10.4×`/call)** |
| ↳ `AIBuildMgr` scoring (`0x008C4FB0` / `0x008939C0`) | Lock-free per-tick enemy unit/struct composition cache shared across all AIs | `0.708 → 0.215 ms/AI` (`0.534 → 0.127 ms` inner) | **`3.3×` (`4.2×` inner)** |
| `Team::update` (`0x00842D90`) | 2×128-bit SSE2 zero-condition fast-skip | Fast-skips `99%+` of inactive team checks | **Near-zero cost** |

> Full 4-way benchmark tables, live shadow determinism logs, and reproduction scripts are in **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)**.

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
| **`F8`** | **ON** | **Deterministic Multi-Core Engine** (5-core collision + zero-waste engine optimizations) | **Yes (100% bit-exact)** |
| **`F7`** | **ON** | **Pathfind Budget Unlock** (raises per-tick pathfinding & repath capacity so large armies stop stalling) | **No (changes repath budget)** |
| **`F9`** | **OFF** | **Core-0 Exclusive Affinity** for the main thread (optional) | **Yes** |

**Multiplayer Lockstep Notes** (Red Alert 3 uses peer-to-peer **deterministic lockstep** with no authoritative host):
- **`F7` (`Pathfind Budget Unlock`) changes game behavior**: all players in the match **must use the exact same `F7` state** (all ON or all OFF, and do not toggle `F7` mid-match), otherwise the match will **desync (Out of Sync)**.
- **`F8` (Deterministic Multi-Core Engine) is strongly recommended for all peers**: even though `F8` is 100% bit-exact and will not cause desync on its own, lockstep waits on every logic tick until **every peer finishes computing the frame** — so if only one player enables `F8`, the match speed is still bottlenecked by the slower peer.

---

## Documentation

| Document | Audience | Contents |
|---|---|---|
| **[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md)** | Engine modders & reviewers | Reverse-engineered hooks, 5-core collision pipeline, `AIGroup`/`0x69D240` equivalence proofs, RA3BattleNet compatibility, and determinism audit |
| **[docs/BENCHMARKS.md](docs/BENCHMARKS.md)** | Developers & testers | Full 4-way benchmark tables, live RA3BattleNet match comparison, `test_determinism.ps1`, `bench_auto.ps1`, and stress-map generator |

---

## Repository Layout

```text
RA3Revo/
├── engine/              # Native x86 C++ DLL, loader, build & test scripts
│   ├── RA3RevoEngine.cpp    # Core hooks, 5-core collision, shadow verifier, crash logger
│   ├── ra3_offsets.h        # Verified Red Alert 3 1.12 vtable/call-site offsets
│   ├── thread_pool.h        # C6-friendly WaitOnAddress worker pool
│   ├── test_determinism.ps1 # Automated live byte-exact shadow determinism self-test
│   └── bench_auto.ps1       # Automated A/B benchmark runner & analyzer
├── docs/                # Deep-dive architecture & benchmark docs
├── benchmarks/          # Reference stress savegames & archived telemetry
├── make_stress_map.py   # Native-script 6-player stress-test map generator
└── ra3_map_io.py        # Lossless RA3 .map RefPack / CkMp chunk I/O
```
