<p align="center">
  <img src="assets/banner.png" alt="RA3Revo — Multi-Core Engine & Toolkit" width="100%">
</p>

# RA3Revo

Experimental **Command & Conquer: Red Alert 3 (`ra3_1.12.game`)** engine performance profiler, multi-core offload framework, and `.map` scripting toolkit.

> **Offline / Local LAN Experimentation Only**
> Do **not** inject `RA3RevoEngine.dll` into RA3BattleNet online rooms. Non-identical pathfinding caps (`F7`) will desync multiplayer unless all peers in a private LAN run the exact same build.

## Components

### 1. Native Engine Mod (`engine/`)
32-bit x86 C++ DLL (`RA3RevoEngine.dll`) compatible with Corona Mod (`RA3LuaBridge.dll` / `EnhancerCorona.dll`) via `.rdata` vtable and verified call-site hooks:
- **Microsecond Subsystem Profiler**: Real-time QPC + RDTSC breakdown of `GameEngine`, `GameClient`, `GameLogic` Phases 1–6, Top-10 `UpdateModule` vtables, `Player::update`, `AISkirmishPlayer`, `AIBuildMgr`, and `PathfindSystem` ring-buffer queue depths.
- **Zen 4 Multi-Core Worker Pool (`thread_pool.h`)**: 6 physical-core lock-free spin + `WaitOnAddress` worker threads (`F8` toggle) running thread-safe per-AI pre-evaluation in parallel.
- **Pathfinding Throttle Unlock (`F7` toggle)**: Raises `PathfindSettings::maxCellsPerFrame` (`2000 -> 16000`) and Queue-2 repath cap (`2 -> 32`) to eliminate late-game troop-command lag.
- **SSE2 `Team::update` Fast-Skip**: 2×128-bit SSE2 zero-check for inactive team script conditions (`0x842D90`).
- **Core-0 Exclusive Affinity (`F9` toggle)**: Isolates the Main Logic Thread on Physical Core 0 while moving render/audio/other threads off Core 0 & its SMT sibling.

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
