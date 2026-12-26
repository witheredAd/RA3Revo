# RA3Revo Engine Modular Architecture & Extension Guide

This guide explains the modular C++ architecture under `engine/src/`, how to build it with either PowerShell or CMake, and how to add a new deterministic optimization module using the `OptRegistry` interface.

---

## 1. Modular Source Layout (`engine/`)

```text
engine/
├── build.ps1                    # Auto-discovers engine/src/*.cpp, parallel /MP MSVC x86 build
├── CMakeLists.txt               # Standard CMake Win32 (x86) build for VS / VS Code / CLion
├── ra3_offsets.h                # Verified Red Alert 3 1.12 vtable/call-site offsets
├── thread_pool.h                # C6-friendly WaitOnAddress worker pool + x87 FPU/MXCSR sync
├── ra3revo_inject.cpp           # Standalone runtime DLL injector
├── run_profiler.bat             # One-click user launcher
└── src/
    ├── opt_registry.h / .cpp    # PatchContext + OptModuleDesc + RA3REVO_REGISTER_OPT macro
    ├── engine_core.h / .cpp     # Shared timers, OptFuncId, telemetry, reversible patcher, VEH crash handler
    ├── shared_ai.h              # Cross-module read-only AI & spatial snapshot POD interfaces
    ├── profiler_xray.h / .cpp   # Profiler timing hooks, RA3REVO_XRAY=1 probes, Auto-ABV, report flusher
    ├── dll_main.cpp             # Binary verification, top-level lifecycle hooks, InitThread, DllMain
    ├── opt_collision.cpp        # [prio 10] 5-core Collision Stage 1/3 + ObjCollMeta + Hook_CollisionUpdate
    ├── opt_pathfind.cpp         # [prio 20] Team::update SSE2 + Squad 0x70CAC0 + Pathfind 0x69C160/0x690680
    ├── opt_ai_strategy.cpp      # [prio 30] 5-core AIStrat_Target (0x8C8E60) + lock-free AIStrat_Cent (0x89D590)
    ├── opt_ai_build.cpp         # [prio 40] 5-core TheAI pre-pass + PlayerCompSnap + Score/PwrAdv/HasObj
    ├── opt_build_grid.cpp       # [prio 50] 4-layer 5-core BuildGrid (0x4E7950) + Cb_C5F100 early-stop
    ├── opt_unit_events.cpp      # [prio 60] FlagDiff (0x6EF5A0) + LocomPick (0x73ABC0) + LuaEventNugget (0x726740)
    └── opt_spatial_target.cpp   # [prio 70] Implicit QuadTree broadphase (TgtFind/Supp/Alt) + AIMicro_Sensor
```

---

## 2. Building from Source (Win32 / x86 MSVC)

> **Important:** Red Alert 3 (`ra3_1.12.game`) is a **32-bit x86** binary using MSVC `__thiscall` and inline x86 assembly (`fnstcw`/`fldcw`/`fdivrp`). Always target **Win32 (x86)**.

### Option A — PowerShell One-Liner (Recommended, auto-discovers `src/*.cpp`)
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
```
Automatically locates Visual Studio 2019/2022 (`vswhere.exe` or `$env:VCVARS32`), compiles every `engine/src/*.cpp` in parallel (`/MP /O2 /MT /W3 /std:c++17`), and outputs `engine\RA3RevoEngine.dll` and `engine\ra3revo_inject.exe`.

### Option B — Standard CMake (`Win32` Generator)
```powershell
cmake -S engine -B build -A Win32
cmake --build build --config Release
```
Outputs directly to `engine\RA3RevoEngine.dll` and `engine\ra3revo_inject.exe` and provides full IDE IntelliSense in Visual Studio / VS Code / CLion.

---

## 3. Adding a New Optimization Function (`OptRegistry` Interface)

Adding a new deterministic optimization requires **zero edits to `dll_main.cpp` or `build.ps1`**:

### Step 1 — Add Telemetry ID (for `[OPT-CUM]` & `bench.py` Scorecards)
In [`engine/src/engine_core.h`](../engine/src/engine_core.h) and [`engine/src/engine_core.cpp`](../engine/src/engine_core.cpp):
1. Add an enum value (e.g. `OF_MY_FUNC`) before `OF_COUNT` in `OptFuncId`.
2. Add its matching display name (e.g. `"MyFunc_ABCDEF"`) in `kOptFuncNames[]`.
3. *(Optional)* If adding a dedicated `[VERIFY]` counter, add `g_verifyMyFuncChk` in `engine_core.h`/`.cpp` and print it in `profiler_xray.cpp`'s `[VERIFY]` summary line.

### Step 2 — Implement & Register `engine/src/opt_<name>.cpp`

Create a single self-contained `.cpp` file under `engine/src/`:

```cpp
#include "engine_core.h"

namespace ra3revo {

namespace {

// Module-private cache (never leaks to other translation units)
static uint32_t g_myCacheGen = 0;

uint32_t __fastcall Hook_MyFunc_ABCDEF(void* self, void*, uint32_t arg) {
    OptFuncScope _of(OF_MY_FUNC); // Automatic OFF vs ON RDTSC timing

    using FnOrig = uint32_t(__thiscall*)(void*, uint32_t);
    auto fnOrig = reinterpret_cast<FnOrig>(0x00ABCDEFu);

    // Always respect F8 live toggle!
    if (!g_multiCoreEnabled.load(std::memory_order_relaxed)) {
        return fnOrig(self, arg);
    }

    // ... fast bit-exact path ...
    uint32_t fastRes = /* compute bit-exact result */ 0;
    addOptFuncFastHit(OF_MY_FUNC);

    // Mandatory live shadow verification under RA3REVO_VERIFY=1
    if (g_verifyEnabled) {
        uint32_t vanRes = fnOrig(self, arg);
        g_verifyChecks++;
        if (fastRes != vanRes) {
            g_verifyMismatches++;
            if (g_logFile && g_verifyMismatchLogs < 32) {
                g_verifyMismatchLogs++;
                fprintf(g_logFile, "[VERIFY-MISMATCH] MyFunc opt=%u van=%u\n", fastRes, vanRes);
                fflush(g_logFile);
            }
        }
    }
    return fastRes;
}

bool installMyOpt(PatchContext& ctx) {
    // Byte-verified & automatically reverted on DLL_PROCESS_DETACH:
    //   ctx.installVtable("Label", slotAddr, expectedOrigFn, &HookFn, &outOrig);
    //   ctx.installCall("Label", callSiteAddr, expectedCallee, &HookFn);
    //   ctx.installBytes("Label", addr, expectedBytes, newBytes, len);
    return ctx.installCall("Sub->MyFunc(ABCDEF)", 0x00123456u, 0x00ABCDEFu,
                           reinterpret_cast<void*>(&Hook_MyFunc_ABCDEF));
}

void clearMyOptCaches() {
    g_myCacheGen++;
}

const OptModuleDesc kOptMyFuncDesc = {
    "opt_my_func",        // Unique module name (logged at [REG] startup)
    80,                   // Priority (lower installs first; 10..70 used by core modules)
    &installMyOpt,        // Required: hook installation callback
    &clearMyOptCaches,    // Optional: called on F8 toggle / Auto-ABV slice switch
    nullptr,              // Optional: called at each major simulation phase boundary
    nullptr,              // Optional: called at TheAI::update begin
    nullptr,              // Optional: called at TheAI::update end
};

RA3REVO_REGISTER_OPT(kOptMyFuncDesc);

} // namespace
} // namespace ra3revo
```

### Step 3 — Build & Verify Bit-Exact Equivalence
```powershell
powershell -ExecutionPolicy Bypass -File engine\build.ps1
python bench.py verify M2_LightAI M1_CollPileup
python bench.py run M1_CollPileup
```

### Mandatory Engineering Rules for New `F8` Optimizations
1. **Zero conflict with RA3BattleNet & Corona Mod**: Never patch `0x00859DFC` (`ShroudShare`), `0x004F85FD`/`0x004F8627` (`Logic.P1` commands), or `RA3LuaBridge.dll` hook targets.
2. **Strict `F8` live toggle support**: When `g_multiCoreEnabled == false`, execute the pure original vanilla function and record its timing via `OptFuncScope` so `bench.py` measures true `OFF -> ON` speedup.
3. **Cross-machine P2P Lockstep safety**:
   - Any worker-thread task dispatched via `g_pool.parallelFor(...)` automatically inherits Main Thread's exact x87 FPU Control Word (`0x007F`) and SSE `MXCSR` (`0x1F80`).
   - Never call RA3 engine functions that check `GetCurrentThreadId() == [0x00D075AC]` or mutate non-atomic lazy caches (`[obj+0x48]` bits 0/1/2) from workers — pre-warm via `prewarmObjectCachesMT(obj)` on the Main Thread first.
   - Commit side effects sequentially on the Main Thread in exact vanilla iteration order.
4. **Zero-mismatch gate**: Every new optimization must include a `g_verifyEnabled` shadow check and pass `python bench.py verify --all` with `Mismatches=0`.
