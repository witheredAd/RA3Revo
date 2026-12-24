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
  - Offloads `CollisionManager` Stage 3 (`0x009980E0`) narrow-phase geometry (`Object::isOverlapping 0x006FBE70`), `AIUpdateInterface::onCollide` (`0x007B78D0` + `0x00796AA0` + `0x0076CEB0` + SSE2 `m_collidedIDs` scan), `CrushCollide` (`0x007A34E0`), and `0x007C8940` pre-filtering across 4 C6-friendly `WaitOnAddress` worker threads + the Main Thread.
  - Dispatches surviving calls sequentially on the Main Thread in **exact vanilla hash-bucket & module order**, with monotonic `[ai+0x1A9]` 1ns fast-skips, direct `handleCollisionWithUnit (0x00786210)` invocation, cooldown no-op elimination, and a per-tick monotonic `0x0069D240` passability cache.
- **O(N²) `AIGroup` Thrashing Fix (`0x0070CAC0`)**:
  - Eliminates the vanilla `AIUpdateInterface::update` (`0x007D9F10`) O(N²) bug where every unit in a waiting team destroyed & rebuilt a brand-new `AIGroup` for all N teammates on every tick (~22,500 heap allocations/tick). Reuses the team's freshly built `AIGroup` within the same `SimFrame` while maintaining exact `TheAI->m_nextGroupID` (`[0xCE8908]+0x38`) and `group->m_id` lockstep parity (**52× faster** on `0x0070CAC0`).
- **Pathfinding Throttle Unlock (`F7` toggle)**: Raises `PathfindSettings::maxCellsPerFrame` (`2000 -> 16000`) and Queue-2 repath cap (`2 -> 32`) without throttling or nerfing AI repathing.
- **SSE2 `Team::update` Fast-Skip**: 2×128-bit SSE2 zero-check for inactive team script conditions (`0x00842D90`).
- **Microsecond Subsystem X-Ray Profiler**: Real-time QPC + RDTSC breakdown of `GameEngine` (including `WaitForRenderThread 0x0099F970`), `GameClient`, `GameLogic` Phases 1–5, Top-5 `UpdateModule` vtables, `CollisionManager` Stages 1–3, `AIBuildMgr`, `AIStrategyMgr`, and `PathfindSystem` queue depths.
- **Laptop-Friendly Power Management (`F9` toggle, default OFF)**: Zero busy-spin workers (`WaitOnAddress(..., INFINITE)`) and unpinned threads by default to prevent laptop STAPM/thermal throttling.

**Verified Automated Benchmark (`stress_seed_origin.RA3Skirmish`, ~7,300 `UpdateModule`s, 38,000+ collision pairs, SimFrame 2405–2524):**
| Configuration | RenderFPS (Avg) | SimHz (Avg) | `CollisionManager` | `AIUpdate::update` (`0x7D9F10`) |
|---|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `10.07 FPS` | `5.03 Hz` | `108.9 ms/tick` | `66.1 ms/tick` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `10.62 FPS` | `5.31 Hz` | `94.6 ms/tick` | `66.3 ms/tick` |
| **+ Phase 3 Deterministic MT (`F7=ON, F8=ON`)** | **`17.17 FPS` (`+70.5%`)** | **`8.61 Hz` (`+71.2%`)** | **`53.7 ms/tick` (`2.03×`)** | **`23.9 ms/tick` (`2.77×`)** |

**Build (MSVC 2022 x86):**
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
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
