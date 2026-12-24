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

**Verified Same-Session Foreground 4-Way Benchmarks (Zero X-Ray Overhead):**

1. **`stress_seed_origin.RA3Skirmish` (~7,100–7,800 `UpdateModule`s, ~42,000 collision pairs):**
| Configuration | RenderFPS (Avg) | RenderFPS (P10 / Min) | SimHz (Avg) | `Coll.S3_Narrow` (Main) | `AIUpdate::update` (`0x7D9F10`) | vs Vanilla / vs Phase 3 |
|---|---:|---:|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `6.52 FPS` | `5.67 / 5.56` | `3.26 Hz` | `149.7 ms/tick` | `29.0 µs/call` | `1.00×` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `10.51 FPS` | `9.39 / 9.39` | `5.26 Hz` | `92.3 ms/tick` | `29.5 µs/call` | `1.61×` |
| + Phase 3 (`54c38ff`, `F7=ON, F8=ON`) | `16.89 FPS` | `15.37 / 15.37` | `8.44 Hz` | `38.8 ms/tick` | `10.6 µs/call` | `2.59×` (`1.00×`) |
| **+ Phase 4 (`F7=ON, F8=ON`)** | **`23.67 FPS`** | **`22.31 / 22.16`** | **`11.86 Hz`** | **`15.0 ms/tick` (`10.0×` less)** | **`6.3 µs/call` (`4.6×`)** | **`3.63×` (`+40.1%` vs P3)** |

2. **`seed_origin_phase3.RA3Skirmish` (~6,600–7,200 `UpdateModule`s, ~57,000 collision pairs):**
| Configuration | RenderFPS (Avg) | RenderFPS (P10 / Min) | SimHz (Avg) | `Coll.S3_Narrow` (Main) | `AIUpdate::update` (`0x7D9F10`) | vs Vanilla / vs Phase 3 |
|---|---:|---:|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `9.87 FPS` | `8.88 / 8.88` | `4.94 Hz` | `102.1 ms/tick` | `16.0 µs/call` | `1.00×` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `8.88 FPS` | `7.77 / 7.77` | `4.44 Hz` | `143.9 ms/tick` | `19.1 µs/call` | `0.90×` |
| + Phase 3 (`54c38ff`, `F7=ON, F8=ON`) | `15.98 FPS` | `14.43 / 14.21` | `7.97 Hz` | `35.3 ms/tick` | `14.2 µs/call` | `1.62×` (`1.00×`) |
| **+ Phase 4 (`F7=ON, F8=ON`)** | **`22.29 FPS`** | **`20.57 / 20.23`** | **`11.12 Hz`** | **`15.4 ms/tick` (`6.6×` less)** | **`6.9 µs/call` (`2.3×`)** | **`2.26×` (`+39.5%` vs P3)** |

> **Live Shadow Determinism Self-Test (`engine\test_determinism.ps1`):** **`6,866,343` live checks, `0` mismatches** (`100%` bit-exact parity).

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
