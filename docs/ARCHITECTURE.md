# RA3Revo Engine Architecture & Determinism Audit Guide

This document explains every runtime modification performed by the modular `RA3RevoEngine.dll` (`engine/src/*.cpp`, see **[docs/CONTRIBUTING.md](CONTRIBUTING.md)** for the `OptRegistry` module layout) against `ra3_1.12.game` (PE timestamp `0x4A53BB67`, image base `0x00400000`, `SizeOfImage = 0x0093B000`) and why every `F8` optimization is **100% bit-exact deterministic**.

---

## 1. Strict Separation: `F8` vs `F7`

- **`F8` (Multi-Core + Zero-Waste Engine)**: Strictly behavior-preserving equivalent acceleration. Produces identical game state, RNG consumption, object coordinates, and `TheAI->m_nextGroupID` as vanilla single-threaded execution.
- **`F7` (Pathfind Throttle Unlock)**: Intentional engine budget adjustment (`PathfindSettings::maxCellsPerFrame` `2000 → 16000` and `Q2_RepathCap` at `0x006B4738` `2 → 32`). Prevents massive armies from freezing in Queue 2, so in private LAN games all peers must match `F7` state (disable at startup with `RA3REVO_NO_F7=1`).

---

## 2. How Hooks Coexist with Vanilla & Corona Mod

`RA3RevoEngine.dll` verifies the target binary header (`verifyTargetBinary()`) before touching memory. It installs:
- `.rdata` vtable slot hooks (e.g., `GameEngine::update`, `GameLogic::update`, `CollisionManager::update`, `PathfindSystem::update`)
- Verified 5-byte `E8`/`E9` call-site patches with original-byte verification (`applyBytesPatch`), all cleanly reverted on `DLL_PROCESS_DETACH`.

Because hooks target `ra3_1.12.game` vtables and verified call sites rather than overwriting mod trampolines, it coexists cleanly with **Corona Mod 3.259** (`RA3LuaBridge.dll` / `EnhancerCorona.dll`) and **RA3BattleNet** (`NativeDll.dll` — all production and X-Ray hooks audited byte-for-byte against `NativeDll.dll` and `RA3LuaBridge.dll` patch sites, explicitly avoiding `0x00859DFC` and `0x004F85FD`/`0x004F8627`).

---

## 3. The 18 Bit-Exact Equivalent Optimizations (`F8`)

### 3.1 5-Core `CollisionManager` Stage 1 Reset (`0x00998010`)
- **Implementation**: `parallelStage1ResetChunk` + `runParallelStage1Reset` (`engine/src/opt_collision.cpp`)
- **Vanilla bottleneck**: Single-threaded traversal across all `1,171` (`0x493`) collision hash buckets resetting `pair->state (+0x10) = 0` and unlinking dead nodes into `[inner + 0xC05C]`.
- **Acceleration**:
  - Partitions the `1,171` buckets into 5 disjoint ranges across 4 `WaitOnAddress` workers + Main Thread.
  - Workers only perform read checks and disjoint writes to `pair->state = 0`.
  - Rare dead pairs (`nodeA->coll == 0 || nodeB->coll == 0`) are collected into per-chunk buffers and unlinked **sequentially on the Main Thread in exact bucket order**, preserving the exact freelist order in `[inner + 0xC05C]`.

### 3.2 5-Core Per-Object Meta Pre-Pass (`ObjCollMeta`)
- **Implementation**: `parallelObjMetaChunk`
- **Vanilla bottleneck**: 50,000+ collision pairs typically involve only ~1,800 unique colliders. Vanilla repeatedly queries each unit's template flags, priority, crush levels, moving state, goal object, wait limits, and collide-module list 60+ times per tick.
- **Acceleration**:
  - Main Thread deduplicates unique colliders via a generation-stamped open-addressed hash table (`internObjMeta`) while collecting pairs.
  - 5 cores precompute read-only per-object invariants (`ObjCollMeta`) once per unique unit using only pure, lock-free leaf reads (no unsafe engine functions or global locks).
  - Pre-scans collide modules to filter known no-op high-frequency modules:
    - `0x007C8940` (no-op when `byte[mod + 0x1C] == 0`)
    - `0x006D40E0` (no-op when `[mod-4]->vfn+0x10` is `0x007A8B80`, or `0x00791FD0` with empty list / null ptr)
    - `0x007CD250` (no-op when `dword[mod + 0x14] == 0`)

### 3.3 5-Core Stage 3 Narrow-Phase & Callback Pre-Filter (`0x009980E0`)
- **Implementation**: `parallelCollStage3Chunk`, `evalAIOnCollideMeta`, `prefilterCrushCollideMeta`, `dispatchDirV3`, `Hook_CollisionUpdate`
- **Two-phase deterministic design**:
  1. **Parallel Read-Only Phase (5 cores)**:
     - Runs pure leaf geometry `Object::isOverlapping (0x006FBE70)` on `state == 0` pairs, writing only each pair's disjoint `pair->state`.
     - Pre-evaluates `AIUpdateInterface::onCollide` (`0x007B78D0` + `0x00796AA0` + `0x0076CEB0` + SSE2 `m_collidedIDs` scan) and `CrushCollide (0x007A34E0)` (including `FrontCrushOnly=1` friendly filtering), storing decisions into per-job `dirA`/`dirB` flags.
  2. **Exact-Order Sequential Commit (Main Thread)**:
     - Iterates `g_collJobs[]` in **exact vanilla hash-bucket order** (`A → B`, then `B → A`).
     - Tracks a per-tick dirty-object set (`g_mutatedObjs`) updated via `ObjCollSnap` whenever any callback modifies coordinates, flags, or AI state. If either unit in a later pair was mutated earlier in the same tick, speculative skips and direct `handleCollisionWithUnit (0x00786210)` calls **immediately fall back to the full vanilla `0x007B78D0`**.
     - Includes idempotent main-thread fast-skips for `blockType 2/3/4` when the unit is already in the exact target wait/brake state, monotonic `[ai + 0x1A9]` 1ns skips, and a per-tick `GoalPass0` monotonicity cache on `0x0069D240` (if a unit's goal cell is passable with `ignoreId = 0`, it is guaranteed passable when ignoring any `otherId`).

### 3.4 O(N²) `AIGroup` Thrashing Fix (`0x0070CAC0`)
- **Implementation**: `Hook_AIUpd_70CAC0` (hooked at `0x007DA152`)
- **Vanilla bottleneck**: Inside `AIUpdateInterface::update (0x007D9F10)`, every waiting unit in an N-unit `Team` destroys and rebuilds a brand-new `AIGroup` containing all N teammates on the exact same tick ($O(N^2)$ heap allocations and list insertions).
- **Acceleration**:
  - Unit #1 of a `Team` on a given `SimFrame` runs vanilla `0x0070CAC0` and caches `{team, group, vecBytes}`.
  - Units #2..#N reuse the freshly built `AIGroup` for an early-exit readiness scan.
  - **Lockstep ID parity**: Increments `TheAI->m_nextGroupID` (`[0x00CE8908] + 0x38`) and updates `group->m_id (+0x18)` on every cache hit so global group IDs remain bit-identical to vanilla.

### 3.5 `Pathfind::isGoalCellPassable (0x0069D240)` Short-Circuit & Early-Exit
- **Implementation**: `eval690680Fast`, `Hook_69C160_ShortCircuit` (`0x0069D4C1`), `Hook_690680_BoolOnly` (`0x0069D4FA`)
- **Vanilla bottleneck**: `0x0069D240` only returns the boolean `(sub_69C160 != 0) && (sub_690680 == 0)`. Both callees are read-only, yet vanilla always runs the slower `0x0069C160` first and then scans every `(2R+1)²` cell in `0x00690680` without early exit or deduplicating multi-cell units.
- **Acceleration**:
  - `eval690680Fast` exits on the first blocking unit and deduplicates units across cells (`seenMov`/`seenStat`/`seenGoal`).
  - Short-circuits `0x0069C160` whenever `eval690680Fast != 0` and no cell contains a building ID (`info + 0x20 == 0`, guaranteeing `0x0069C160` cannot alter `ignoreId`).
  - Uses a 1-slot handoff (`g_pass690680Ctx`) so passing calls do not scan the grid twice.

### 3.6 SSE2 `Team::update` Fast-Skip (`0x00842D90`)
- **Implementation**: `Hook_Team_Update`
- Replaces the 32-byte scalar zero scan over `[team + 0x34 .. 0x53]` with two 128-bit SSE2 loads (`_mm_loadu_si128` + `_mm_or_si128`).

### 3.7 5-Core Deterministic AI Tactical Target Acquisition (`0x008C8E60` / `0x0089BF30`)
- **Implementation**: `Hook_Strat_8C8E60` (vtable slot `0x00C60DE4`), `getOrBuildZoneCandSlice`, `findBestTargetFast`, `parallelStratTargetChunk`
- **Vanilla bottleneck**: Inside `AIStrategyMgr.Sub1`, `0x008C8E60` calls `0x0089BF30` for **every idle unit** in every tactical squad. Each call walks enemy unit (`0x0D`) and structure (`0x0A`) red-black trees (`0x4E02A0`), acquires the global `0xCD8D80` mutex and runs a 32-bit `DIV` hash lookup per candidate, and calls `AITargetHandler::canTarget (0x007FE650)` *before* checking squared distance.
- **Acceleration**:
  - Builds a lock-free per-tick flat `ZoneCandCache` (`{obj, x, y, z}`) ONCE per `(SimFrame, zoneId)` shared across all AI players, pre-filtering dead/untargetable objects.
  - Prunes by exact IEEE-754 distance (`((dz*dz) + (dy*dy)) + (dx*dx)`) **before** calling audited read-only `0x007FE650`, eliminating ~90%+ of `canTarget` calls while preserving exact tie-breaking order across equal-priority zone tiers.
  - Evaluates idle squad members in parallel across 5 cores (`parallelStratTargetChunk`) and commits orders (`0x00571F60` + `0x008B39F0`) sequentially on the Main Thread in exact squad member order (**`10.4×` faster per call**, **`3.0×` faster `AI.StrategyMgr`**).

### 3.8 Lock-Free Per-Tick Enemy Composition Cache for `AIBuildMgr` (`0x008939C0`)
- **Implementation**: `Hook_BldScore_8939C0` (call sites `0x008C5086` and `0x008C513F`), `getOrBuildPlayerCompSnap`, `getOrBuildSkirmishComp`
- **Vanilla bottleneck**: `Bld.sub_8C4FB0` scores multiple buildable templates per AI player per tick by calling `0x008939C0`. Every single call rebuilds `myArmyComp`, `enemyUnitsComp`, and `enemyStructsComp` from scratch — walking all enemy `0x0D` and `0x2E` RB-trees and locking global `0xCD8D80` per object — even though none of those compositions depend on the candidate template.
- **Acceleration**:
  - Builds a lock-free per-tick `PlayerUnitCache` (unit coords + pre-aggregated structure template histograms) shared across all AI players.
  - Builds `myArmyComp`, `enemyUnitsComp`, and `enemyStructsComp` ONCE per AI player per tick, reuses them across all scored templates, and frees all temporary trees via RA3's own `0x005C7050` at the end of `Hook_TheAIUpdate` (**`2.0×–4.2×` faster `0x008939C0`**, bit-exact IEEE-754 float parity).

### 3.9 Static Terrain-Layer Caching, Byte-Mask Rejection & `Cb_C5F100` Early-Stop for `BuildGrid` (`0x004E7950`)
- **Implementation**: `Hook_BuildGrid_4E7950` (call sites `0x008848B2` and `0x008C2FF8`)
- **Vanilla bottleneck**: `AIHasBuildableSpaceHeuristic (0x00884820)` scans the entire map build grid (`0x004E7950`), re-evaluating static cliff/water/impassable terrain bits on every cell on every invocation (`13.4 ms/call`, spiking up to `43.4 ms` on 8-player maps).
- **Acceleration**:
  - Precomputes an immutable static terrain/cliff passability mask once per map load and combines it with live dynamic occupancy checks + same-tick `(player, template)` memoization.
  - **`v0.1.3` Early-Stop Fast Path**: Detects `Cb_C5F100` (`AIHasBuildableSpaceHeuristic` counter callback) when `needToStop <= 64`, stopping immediately after finding the exact threshold count of valid cells instead of dispatching a full-map scan (**`2.97×`** faster, reducing max spikes from `43.35 ms` to `11.61 ms`, verified bit-exact via `BldGrid`).

### 3.10 5-Core `TheAI::update` Read-Only Pre-Evaluation & Value-Keyed `AIHasObject` / `AIPowerAdvantage` (`0x0089B9F0` / `0x0089AE70`)
- **Implementation**: `runParallelAIPrePassImpl`, `buildParPlayerSlot`, `Hook_HasObj_89B9F0`, `Hook_PwrAdv_89AE70`
- **Acceleration (`v0.1.3`)**:
  - When live AI snapshot demand exceeds the adaptive light-load guard (`>= 1,400` entries), pre-builds every active player's `PlayerCompSnap` (`0x0D` units + `0x2E` structure histograms) and `Player0FSnap` (`0x0F` underwater-classified template buckets) across **5 CPU cores** into disjoint per-player buffers before flattening deterministically on the Main Thread (`0.33–0.57 ms` wall time).
  - Adds value-keyed `HasObjMemo` caching across distinct parameter structs with identical filter bytes (**`13.2×–30.9×`** faster `AIHasObj`, **`2.77×–2.85×`** faster `AIPwrAdv`, **`1.96×`** faster `TheAI::update` on `M1` and **`2.82×`** lower `TheAI` max spikes on Corona).

### 3.11 SSE2 88-Byte Flag-Transition Compare & Listener Filter (`0x006EF5A0`)
- **Implementation**: `Hook_FlagDiff_6EF5A0` (`0x007A9878`)
- **Vanilla bottleneck**: Called ~2,000–3,000 times per tick inside `AIUpdateInterface`; copies 88 bytes of `ModelCondition` and `ObjectStatus` flags to the stack (`rep movsd`) and scans global Lua flag-event arrays (`0x005A2750` / `0x005A2850`) even when no flags changed or the unit's template listens to none of those events.
- **Acceleration**:
  - Compares all 88 bytes in-place via SSE2 (`_mm_xor_si128`) with zero stack copy, and pre-indexes matching global flag events per `LuaEventList*` (**`4.3×–6.0×` faster** on Corona, **`2.0×`** on Vanilla).

### 3.12 Single-Locomotor Identity Short-Circuit (`0x0073ABC0`)
- **Implementation**: `Hook_LocomPick_73ABC0` (`0x007DD065`)
- Short-circuits surface-cell locomotor lookup when `m_curLocomotor != nullptr` and the unit's active locomotor set contains only that exact locomotor (mathematically guaranteed no-op in `0x0070CEB0` + `0x006EF43D`; **`2.2×–2.6×` faster**, ~85% hit rate).

### 3.13 Inline `LuaListenerFilter` for `LuaEventNugget` (`0x00726740`)
- **Implementation**: `Hook_Nugget726740_FindTpl` (`0x00726760`) + `Hook_Nugget726740_Query` (`0x007267E4`)
- Chains a stack `PartitionFilter` backed by a 4,096-slot `(LuaEventList*, eventHash)` L1 cache onto `PartitionManager::iterateObjectsInRange`, rejecting dead objects and non-listeners *before* heap vector insertion, distance quicksort (`sortMode = 1`), and `0x005A0060` dispatch (filters out **82%–87%** of candidate objects on Corona PathXF with `0` mismatches).

### 3.14 Lock-Free Army Centroid for `AIStrategyMgr.Sub0` (`0x0089D590`, `v0.1.3`)
- **Implementation**: `Hook_StratCentroid_89D590` (call site `0x008C9F90`)
- Computes each player's unit centroid directly from the 5-core `PlayerCompSnap` array (eliminating per-unit `0x00CD8D80` mutex locks and hash lookups) using inline x87 `fild` + `fld1` + `fdivrp` + `fmul` instructions for bit-exact IEEE-754 parity (**`19.6×–36.2×`** faster, `0` mismatches).

### 3.15 Zero-Alloc Implicit Per-Player QuadTree Broadphase for `AITargetHandler` (`0x00836A80` / `0x00835770` / `0x00835930`, `v0.1.3`)
- **Implementation**: `qtHasAnyCandidate`, `Hook_TgtFind_836A80` (`0x00837968` / `0x008379B1` / `0x008379D3`), `Hook_TgtSupp_835770` (`0x008368C8`), `Hook_TgtAlt_835930` (`0x00837A81` / `0x00837B8B`)
- Reads SAGE's live 21 per-player implicit linear QuadTrees (`[pm + 0x18 + slot*16]`) directly with zero maintenance overhead and zero heap allocations, skipping `Slot 21` (matching all 14 `PartitionFilter::wantSlot21() == false` vtables), checking distance on hot `PartitionData` first, and reusing proven-empty disks across back-to-back `visionRange → weaponRange` calls within the same `UpdateModule` via the Triangle Inequality (**`1.41×–1.63×`** on Vanilla `M1`/`M2`, **`1.02×–1.03×`** on dense Corona combat; verified bit-exact alongside `RA3LuaBridge.dll`'s conjunctive `0x00836EEB` filter patch with `0` mismatches).

### 3.16 Adaptive 3-Regime Zero-Alloc Squad Radar for `AIMicroManager::gatherSensorInfo` (`0x008C6780`, `v0.1.3`)
- **Implementation**: `Hook_MicroSensor_8C6780` (`0x008CDBA8`) + `Hook_MicroSensor_Query_8C6AF5` (`0x008C6AF5`)
- Uses a ref-counted static `QtIterVec` (`refCount = 0x3FFFFFFF`) to eliminate per-unit `malloc`/`free`, matching `0x0084F0C0`'s mobile-unit filter and choosing dynamically among: (A) 1-pass squad bounding-disk empty skip (`uCnt >= 4`), (B) 5-core parallel enemy-QuadTree pre-gather (`uCnt >= 16`), or (C) direct 1-pass zero-alloc enemy-QuadTree gather (`uCnt < 16`) (**`1.20×`** on Corona, **`1.02×`** on `M1`, `0` mismatches).

---

## 4. Disclosed Benign Dead-Store Detail (`Benign470`)

During disassembly and live shadow verification, one benign 4-byte difference was identified and explicitly tracked:
- When vanilla `AIUpdateInterface::onCollide (0x007B78D0)` early-exits on cooldown, it writes `otherId` to `[ai + 0x470]` before immediately returning.
- Full-binary cross-reference analysis of `ra3_1.12.game` confirmed `[ai + 0x470]` is dead storage on that path and never read by subsequent logic or checksums.
- The live shadow verifier tracks it separately as `Benign470` while enforcing strict byte-for-byte equality on every other byte of `AIUpdateInterface` (`0x540` bytes), object position/flags, and teammate state.

---

## 5. Worker Pool, Cross-Machine P2P Determinism & Crash Diagnostics

- **C6-Friendly Worker Pool (`engine/thread_pool.h`)**: 4 worker threads sleep on `WaitOnAddress(..., INFINITE)` (zero busy-spin) to prevent laptop thermal/STAPM throttling when idle.
- **Cross-Machine P2P Lockstep Hardening (`v0.1.4`)**:
  - **x87 FPU Control Word & SSE `MXCSR` Sync (`engine/thread_pool.h`)**: Direct3D 9 configures RA3's Main Thread x87 FPU to **24-bit single precision (`0x007F`)**, whereas fresh Windows worker threads default to **53-bit (`0x027F`)**. `WorkerPool::parallelFor` captures Main Thread `fnstcw` and `_mm_getcsr() & 0xFFC0u` prior to publishing `m_gen`, and each worker applies `fldcw` / `_mm_setcsr` whenever its cached control state differs — guaranteeing bit-identical x87/SSE results regardless of which thread steals a chunk across peers (verified live as `FPU=0x007F MXCSR=0x1F80`).
  - **Main-Thread Pre-Warming of `Object` Lazy Cache Bits (`[obj+0x48]` bits 0/1/2, `prewarmObjectCachesMT`)**: Before waking workers for collision narrow-phase (`Hook_CollisionUpdate`) or tactical targeting (`Hook_Strat_8C8E60`), the Main Thread pre-warms dirty objects' cached direction vector (`0x007E2920`, bit 0 — prevents concurrent `fsincos` + non-atomic `or [obj+0x48], 1` from worker `0x006FBE70`), terrain height (`0x007DF6D0`, bit 1 — prevents worker `GetCurrentThreadId() != [0x00D075AC]` stale-height skip), and terrain/water height (`0x007E2A90`, bit 2 — prevents `or [esi+48h], 4` before `movss [esi+5Ch]` read races).
  - **Phase-Boundary Hygiene Guard**: `g_updModStep` is incremented and `g_emptyTgtDisk` is invalidated at every major simulation phase entry (`GameLogicUpdate`, `PartitionUpdate`, `CollisionUpdate`, `TheAIUpdate`, `PathfindUpdate`, `ScriptEngineUpdate`).
- **Built-in VEH Crash Logger (`CrashVehHandler`)**: Logs fatal exceptions (`0xC0000005`, `0xC000001D`, `0xC0000094`, `0xC0000409`, `0xC00000FD`) with exact `EIP`, `Module+Offset`, `TID` vs `MainTID`, `F7`/`F8` state, registers, and 16 stack dwords to `engine/ra3revo_profile.log` before returning `EXCEPTION_CONTINUE_SEARCH`.
- **Diagnostic Environment Variables**:
  - `RA3REVO_NO_MT=1` — start with `F8` disabled
  - `RA3REVO_NO_F7=1` — start with `F7` disabled
  - `RA3REVO_VERIFY=1` — enable live byte-exact shadow determinism verifier
  - `RA3REVO_XRAY=1` — enable deep `AIUpdateInterface` / `AIStrategyMgr` inner RDTSC probes
  - `RA3REVO_STRESS_TOGGLE=1` — rapidly toggle `F8` every 3 frames and `F7` every 5 frames for stability testing
