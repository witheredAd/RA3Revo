<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Multi-Core Engine & Toolkit" width="100%">
</p>

# RA3Revo

Experimental **Command & Conquer: Red Alert 3 (`ra3_1.12.game`)** engine performance profiler, multi-core offload framework, and `.map` scripting toolkit.

> **Offline / Local LAN Experimentation Only**
> Do **not** inject `RA3RevoEngine.dll` into RA3BattleNet online rooms. Non-identical pathfinding caps (`F7`) will desync multiplayer unless all peers in a private LAN run the exact same build.

## Components

### 1. Native Engine Mod (`engine/`)
32-bit x86 C++ DLL (`RA3RevoEngine.dll`) compatible with Vanilla 1.12 and Corona Mod (`RA3LuaBridge.dll` / `EnhancerCorona.dll`) via `.rdata` vtable and verified call-site hooks:
- **100% Deterministic 5-Core Collision Engine (`F8` toggle)**:
  - **5-Core `CollisionManager` Stage 1 Reset (`0x00998010`)**: Partitions all 1,171 collision hash buckets across 5 cores for disjoint dirty-pair resets, with deterministic sequential dead-node unlinking into the vanilla freelist (`[inner+0xC05C]`) (**4× faster**).
  - **5-Core Per-Object Pre-Pass (`ObjCollMeta`)**: Computes per-unit invariants (`isMoving`, `v274`, `6EF8A0`, `goalObj`, `waitLim`, `crusherLv`/`crushableLv`, `maxSpd75C`/`curSpd6DD`, collide module masks) once per ~1,800 unique colliders instead of redundantly 80,000+ times per tick.
  - **5-Core Stage 3 Narrow-Phase & Pre-Filtering (`0x009980E0`)**: Offloads `Object::isOverlapping (0x006FBE70)`, `AIUpdateInterface::onCollide` (`0x007B78D0` + `0x00796AA0` + `0x0076CEB0` + SSE2 `m_collidedIDs`), `CrushCollide (0x007A34E0)` (including `FrontCrushOnly=1` friendly filtering), and dead-module filtering (`0x007C8940`, `0x006D40E0`, `0x007CD250`) across 4 C6-friendly `WaitOnAddress` worker threads + Main Thread.
  - **Exact-Order Sequential Dispatch**: Dispatches surviving calls on the Main Thread in **exact vanilla hash-bucket & module order**, with monotonic `[ai+0x1A9]` 1ns fast-skips, direct `handleCollisionWithUnit (0x00786210)` calls, idempotent `blockType 2/3/4` & live speed-match inline fast-paths, and a per-tick monotonic `0x0069D240` passability cache.
- **Pathfind Cell-Passability Short-Circuit & Early-Exit (`0x0069D240`)**:
  - Replaces `0x0069D4FA -> 0x00690680` with an early-exit + per-object deduplicating occupancy check (exiting on the very first blocking unit instead of summing penalties across all `(2R+1)²` cells) and short-circuits `0x0069D4C1 -> 0x0069C160` whenever fast occupancy already proves the cell blocked without a building-ID override (**~4–13× faster** across `AIUpdateInterface::update` and `CollisionManager`).
- **O(N²) `AIGroup` Thrashing Fix (`0x0070CAC0`)**:
  - Eliminates the vanilla `AIUpdateInterface::update` (`0x007D9F10`) O(N²) bug where every unit in a waiting team destroyed & rebuilt a brand-new `AIGroup` for all N teammates on every tick (~22,500 heap allocations/tick). Reuses the team's freshly built `AIGroup` within the same `SimFrame` while maintaining exact `TheAI->m_nextGroupID` (`[0xCE8908]+0x38`) and `group->m_id` lockstep parity (**52× faster** on `0x0070CAC0`).
- **Built-in Live Shadow Determinism Verifier (`RA3REVO_VERIFY=1` & `engine/test_determinism.ps1`)**:
  - Verifies **every single skip and fast-path live against the vanilla game functions byte-for-byte** (covering `AIUpdate::onCollide` skips, `Dir786` arguments, `blockType 4` inline float bits, `CrushCollide`/`0x7C8940`/`0x6D40E0`/`0x7CD250` skips, `0x00690680`/`0x0069C160`, `Squad70CAC0`, `Team::update` SSE2, and 5-core `Stage1_Reset`). Zero overhead when unset.
- **Pathfinding Throttle Unlock (`F7` toggle)**: Raises `PathfindSettings::maxCellsPerFrame` (`2000 -> 16000`) and Queue-2 repath cap (`2 -> 32`) without throttling or nerfing AI repathing.
- **SSE2 `Team::update` Fast-Skip**: 2×128-bit SSE2 zero-check for inactive team script conditions (`0x00842D90`).
- **Microsecond Subsystem X-Ray Profiler**: Real-time QPC + RDTSC breakdown of `GameEngine`, `GameClient`, `GameLogic` Phases 1–5, Top-5 `UpdateModule` vtables, `CollisionManager` Stages 1–3, `AIBuildMgr`, `AIStrategyMgr`, and `PathfindSystem` queue depths (plus opt-in deep `RA3REVO_XRAY=1` inner probes).
- **Laptop-Friendly Power Management (`F9` toggle, default OFF)**: Zero busy-spin workers (`WaitOnAddress(..., INFINITE)`) and unpinned threads by default to prevent laptop STAPM/thermal throttling.

**Verified Paired Back-to-Back Benchmark — Extreme Load (`seed_origin_phase3.RA3Skirmish`, ~6,700–7,000 `UpdateModule`s, 57,349 collision pairs, same thermal state):**
| Configuration | RenderFPS (Avg) | RenderFPS (P10 / Min) | SimHz (Avg) | `Coll.S3_Narrow` (Main) | `AIUpdate::update` (`0x7D9F10`) |
|---|---:|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `5.96 FPS` | `4.55 / 4.55 FPS` | `2.96 Hz` | `207.8 ms/tick` | `54.3 µs/call` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `5.12 FPS` | `3.96 / 3.96 FPS` | `2.55 Hz` | `254.8 ms/tick` | `22.9 µs/call` |
| **+ Phase 4 Full (`F7=ON, F8=ON`)** | **`12.96 FPS` (`+117.4%` / `2.17×`)** | **`11.86 / 10.46 FPS` (`2.61×`)** | **`6.48 Hz` (`2.19×`)** | **`22.1 ms/tick` (`9.4×` less)** | **`12.4 µs/call` (`4.38×`)** |

> Under cool/plugged-in boost on the same `seed_origin_phase3` seed, Phase 4 reaches **`20.95 FPS` avg / `22.2 FPS` peak**.
> **Live Shadow Determinism Self-Test (`engine\test_determinism.ps1`):** **`6,866,343` live checks, `0` mismatches** (`100%` bit-exact parity).

**Previous Mid-Load Benchmark (`stress_seed_origin.RA3Skirmish`, ~7,300 `UpdateModule`s, 38,000+ collision pairs, SimFrame 2405–2524):**
| Configuration | RenderFPS (Avg) | SimHz (Avg) | `CollisionManager` | `AIUpdate::update` (`0x7D9F10`) |
|---|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `10.07 FPS` | `5.03 Hz` | `108.9 ms/tick` | `66.1 ms/tick` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `10.62 FPS` | `5.31 Hz` | `94.6 ms/tick` | `66.3 ms/tick` |
| **+ Phase 3 Deterministic MT (`F7=ON, F8=ON`)** | **`17.17 FPS` (`+70.5%`)** | **`8.61 Hz` (`+71.2%`)** | **`53.7 ms/tick` (`2.03×`)** | **`23.9 ms/tick` (`2.77×`)** |

**Build (MSVC 2022 x86):**
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
```

**Automated Determinism Self-Test (`RA3REVO_VERIFY=1`):**
```powershell
powershell -ExecutionPolicy Bypass -File engine\test_determinism.ps1 -SaveFile benchmarks\seed_origin_phase3.RA3Skirmish -DurationSec 18
```

**Run (local skirmish):**
Double-click `engine\run_profiler.bat` (auto-attaches to `ra3_1.12.game` and streams live metrics).

### 2. Map Chunk & Lua Toolkit
- `ra3_map_io.py`: Lossless RA3 `.map` RefPack decompressor/compressor and `CkMp` chunk reader/writer.
- `patch_map.py`: CLI patcher for injecting Lua 4.0 scripts into RA3 `.map` files with RefPack round-trip verification.
- `lua_patches/`: Experimental PathXF map script patches (`dissident_fix.lua`, `ai_commander_guard.lua`).

### 3. Automated Benchmarking (`make_stress_map.py` & `engine/bench_auto.ps1`)
- `make_stress_map.py`: Builds **`RA3Revo_StressBench`**, a 100% native-script vanilla 6-player stress-test map (zero Lua / zero mod-asset dependencies) that gives all 6 players unlimited economy/power and spawns 72 heavy mixed combat units every 5 seconds with `TEAM_HUNT` to saturate RA3's engine (`15,000–20,000+ UpdateModule`s) within ~30–60 seconds.
- `engine/bench_auto.ps1`: Automated A/B benchmark runner and telemetry analyzer:
  - **Vanilla Auto-Run (Mode A)**: Launches `ra3_1.12.game -win -xres 800 -yres 600 -file "<seed.RA3Skirmish>"`, injects `RA3RevoEngine.dll`, captures N seconds of live telemetry, closes the game cleanly, archives CSV/log to `benchmarks\`, and prints a summary table.
  - **Corona Attach (Mode B)**: `-AttachOnly` waits for a CoronaLauncher-started match, injects `RA3RevoEngine.dll`, and captures N seconds without closing the game.
  - **Offline A/B Compare (Mode C)**: `-ReportOnly <csv> -CompareWith <baseline.csv>` prints FPS / SimHz / subsystem `%Wall` deltas and the peak-load detailed breakdown.
