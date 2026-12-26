# Benchmarks & Automated Verification

All benchmarks below were run in the **same session** with the game window in the **foreground** (zero `RA3REVO_XRAY` overhead) on `ra3_1.12.game` (`-win -xres 800 -yres 600`), to eliminate laptop CPPC background-window boost skew.

---

## 1. Multi-Scenario Real-Combat & Stress Benchmarks (`v0.1.3` vs `v0.1.2` vs Vanilla)

### Benchmark A: Corona Mod 3.259 + PathXF Symmetric 5-Slice Sandwich (`corona_pathxf_seed2.RA3Skirmish`)
- **Workload**: Real 8-player dispersed late-game save (~16,600 `UpdateModule`s, ~3,000 units, ~950 collision pairs, zero `RA3REVO_XRAY` overhead).
- **Method**: Time-centroid-matched 5-slice symmetric interleaving (`OFF_1 → ON_1 → OFF_2 → ON_2 → OFF_3`, 8s each, centroid `t = 20.0s` for both `OFF` and `ON` to cancel battle-escalation drift) followed by live `VERIFY` (`522,708` checks in `v0.1.3`, `0` mismatches).

| Slice / Summary (`v0.1.3`) | Frame Range | Avg RenderFPS | Avg SimHz | Logic Tick Cost |
|---|---:|---:|---:|---:|
| `OFF_1` (`F8=OFF`) | `4418..4514` | `24.05 FPS` | `11.96 Hz` | `83.58 ms/tick` |
| `ON_1` (`F8=ON`) | `4514..4611` | `24.25 FPS` | `12.12 Hz` | `82.47 ms/tick` |
| `OFF_2` (`F8=OFF`) | `4611..4704` | `23.12 FPS` | `11.56 Hz` | `86.49 ms/tick` |
| `ON_2` (`F8=ON`) | `4704..4804` | `24.90 FPS` | `12.45 Hz` | `80.33 ms/tick` |
| `OFF_3` (`F8=OFF`) | `4804..4901` | `24.07 FPS` | `12.10 Hz` | `82.67 ms/tick` |
| **Centroid-Matched Result (`v0.1.3`)** | **`OFF` vs `ON`** | **`23.59 → 24.57 FPS` (`+4.16%`)** | **`11.86 → 12.29 Hz`** | **`84.81 → 81.40 ms` (`+4.18%`)** |

**Average FPS & Low FPS Progression (`v0.1.2` vs `v0.1.3` on `corona_pathxf_seed2`):**

| Metric | `v0.1.2` (`OFF → ON`) | **`v0.1.3` (`OFF → ON`)** | Incremental `v0.1.3` vs `v0.1.2` |
|---|---:|---:|---:|
| **Avg FPS (Centroid-Matched)** | `21.52 → 21.90` (`+1.76%`) | **`23.59 → 24.57`** (**`+4.16%`**) | **`+2.4%` additional Avg FPS** |
| **Logic Tick Speed (`ms/tick`)** | `93.17 → 91.07 ms` (`+2.31%`) | **`84.81 → 81.40 ms`** (**`+4.18%`**) | **`+1.9%` additional tick speed** |
| **~1% Low FPS** (`1000 / (2s LogicMax + EngineAvg)`) | `9.21 → 11.79` (`+28.0%`) | **`9.25 → 13.51`** (**`+46.1%`**) | **`+14.6%` higher ~1% Low FPS** |
| **Worst-Frame 0.1% Low FPS** | `6.27 → 9.79` (`+56.1%`) | **`5.79 → 10.55`** (**`+82.2%`**) | **`+7.8%` higher 0.1% Low FPS** |
| **Avg 2s-Window Worst Logic Spike** | `106.9 → 79.3 ms` | **`109.8 → 68.7 ms`** | **`-10.6 ms` lower peak stutter** |
| **`TheAI::update` Max Single-Tick Spike** | `78.0 → 45.2 ms` (`1.73×`) | **`101.1 → 35.9 ms`** (**`2.82×`**) | **`-9.3 ms` lower AI spike** |

**Per-Release Normalized Contribution on `corona_pathxf_seed2` (normalized to `v0.1.3` `84.81 ms/tick` baseline; 18 tracked functions `11.57 → 6.64 ms/tick`, `-4.94 ms/tick` total reduction):**
- **`v0.1.0`** (`Coll_Stage1/3`, `Team_Update`, `Squad_70CAC0`, `Path_69C160/690680`): `-0.40 ms/tick` (**8%** of tracked reduction)
- **`v0.1.1`** (`AIBld_Score` v1, `AIStrat_Target`): `-0.54 ms/tick` (**11%** of tracked reduction)
- **`v0.1.2`** (`BuildGrid` static mask `2.65×`, `FlagDiff` `4.67×`, `AIHasObj` v1 `2.20×`, `LocomPick` `2.25×`, `AIPwrAdv` v1 `2.23×`, `NuggetEvt` `1.03×`): **`-3.57 ms/tick`** (**72%** of tracked reduction)
- **`v0.1.3`** (Incremental over `v0.1.2`: `AIHasObj` `2.20× → 13.23×` `-0.24 ms`, `BuildGrid` `Cb_C5F100` early-stop `2.65× → 2.97×` `-0.07 ms`, `AIMicro_Sensor` `1.20×` `-0.06 ms`, `AIStrat_Cent` `19.58×` `-0.03 ms`, `TgtFind`/`TgtSupp`/`Score`/`PwrAdv` `-0.05 ms`): **`-0.45 ms/tick`** tracked (**9%**) and **`-10.6 ms` average worst-frame spike** (`~1% Low` `11.79 → 13.51 FPS`)

### Benchmark B: Chokepoint Army Collision Stress Suite (`M1_CollPileup` — `seed_origin_phase3.RA3Skirmish`)
- **Automated `engine/eval_suite.ps1 -Scenario M1_CollPileup` (`v0.1.3`, `scorecard_20261225_230331.md`)**:
  - **Avg FPS**: `9.08 → 22.73 FPS` (**`2.50×`**; steady-state 2s avg `8.73 → 22.98 FPS`, `2.63×`)
  - **Low FPS**: 2s P10 Low **`7.58 → 21.61 FPS` (`2.85×`)**, single-frame ~1% Low **`4.99 → 16.10 FPS` (`3.23×`)**, worst-frame 0.1% Low **`3.24 → 5.77 FPS` (`1.78×`)**
  - **`TheAI::update`**: `10.92 → 5.57 ms/tick` (**`1.96×`**) with `0.33 ms/tick` 5-core pre-pass wall time
  - **Verification**: **`9,389,323` live shadow checks, `0` mismatches** (`Coll_Stage3_NarrowMT` `6.05×`, `AIStrat_Cent_89D590` **`36.15×`**, `AIHasObj_89B9F0` **`30.93×`**, `AIBld_Score_8939C0` **`3.14×`**, `TgtFind_836A80` **`1.41×`** `-1.25 ms/tick`, `AIMicro_Sensor_8C6780` **`1.02×`**)
  - **Incremental `v0.1.3` over `v0.1.2` on `M1`**: **`-1.31 ms/tick`** net (`TgtFind` `-1.25 ms`, 5-core AI pre-pass `-0.39 ms`, pool wall `+0.33 ms`; `21.24 → 22.73 FPS`), while `v0.1.0` accounts for `~90%` (`-118.5 ms/tick`) and `v0.1.1` accounts for `~4.1%` (`-5.43 ms/tick`) of the `2.50×` pileup gain.

### Benchmark C: Light-Load AI Regression Guard (`M2_LightAI` — `m2_aibuild_seed.RA3Skirmish`)
- **Automated `engine/eval_suite.ps1 -Scenario M2_LightAI` (`v0.1.3`, `scorecard_20261225_225803.md`)**:
  - **Avg FPS**: `30.04 → 30.04 FPS` (**`1.00×`**), **2s P10 Low**: `30.18 → 30.0+ FPS` (zero light-load MT wakeup regression due to adaptive `>= 1,400` snapshot-entry threshold)
  - **Per-Function Highlights**: `AIStrat_Cent_89D590` **`4.47×`**, `AIHasObj_89B9F0` **`1.97×`**, `TgtFind_836A80` **`1.63×`**, `AIMicro_Sensor_8C6780` **`1.01×`**
  - **Verification**: **`358,556` live shadow checks, `0` mismatches**.

---

## 2. Historical 4-Way Progression Benchmarks

### Benchmark 1: `stress_seed_origin.RA3Skirmish`
Load: ~7,100–7,800 `UpdateModule`s, ~42,000 collision pairs.

| Configuration | RenderFPS (Avg) | P10 / Min | SimHz (Avg) | `Coll.S3_Narrow` (Main) | `AIUpdate::update` (`0x7D9F10`) | vs Vanilla / vs Phase 3 |
|---|---:|---:|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `6.52 FPS` | `5.67 / 5.56` | `3.26 Hz` | `149.7 ms/tick` | `29.0 µs/call` | `1.00×` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `10.51 FPS` | `9.39 / 9.39` | `5.26 Hz` | `92.3 ms/tick` | `29.5 µs/call` | `1.61×` |
| + Phase 3 (`54c38ff`, `F7=ON, F8=ON`) | `16.89 FPS` | `15.37 / 15.37` | `8.44 Hz` | `38.8 ms/tick` | `10.6 µs/call` | `2.59×` (`1.00×`) |
| + Phase 4 (`F7=ON, F8=ON`) | `23.67 FPS` | `22.31 / 22.16` | `11.86 Hz` | `15.0 ms/tick` (`10.0×` less) | `6.3 µs/call` (`4.6×`) | `3.63×` (`+40.1%` vs P3) |
| **+ Phase 5A+5B (`v0.1.1`, `F7=ON, F8=ON`)** | **`24.03 FPS`** | **`22.30 / 22.30`** | **`12.03 Hz`** | **`15.4 ms/tick`** | **`6.3 µs/call` (`4.6×`)** | **`3.69×` (`TheAI` `2.4×` faster)** |

### Benchmark 2: `seed_origin_phase3.RA3Skirmish`
Load: ~6,600–7,200 `UpdateModule`s, ~57,000 collision pairs.

| Configuration | RenderFPS (Avg) | P10 / Min | SimHz (Avg) | `Coll.S3_Narrow` (Main) | `AIUpdate::update` (`0x7D9F10`) | vs Vanilla / vs Phase 3 |
|---|---:|---:|---:|---:|---:|---:|
| Pure Vanilla (`F7=OFF, F8=OFF`) | `9.87 FPS` | `8.88 / 8.88` | `4.94 Hz` | `102.1 ms/tick` | `16.0 µs/call` | `1.00×` |
| + `F7` PathUnlock (`F7=ON, F8=OFF`) | `8.88 FPS` | `7.77 / 7.77` | `4.44 Hz` | `143.9 ms/tick` | `19.1 µs/call` | `0.90×` |
| + Phase 3 (`54c38ff`, `F7=ON, F8=ON`) | `15.98 FPS` | `14.43 / 14.21` | `7.97 Hz` | `35.3 ms/tick` | `14.2 µs/call` | `1.62×` (`1.00×`) |
| + Phase 4 (`F7=ON, F8=ON`) | `22.29 FPS` | `20.57 / 20.23` | `11.12 Hz` | `15.4 ms/tick` (`6.6×` less) | `6.9 µs/call` (`2.3×`) | `2.26×` (`+39.5%` vs P3) |
| **+ Phase 5A+5B (`v0.1.1`, `F7=ON, F8=ON`)** | **`22.70 FPS`** | **`20.70 / 20.60`** | **`11.33 Hz`** | **`14.0 ms/tick` (`7.3×` less)** | **`6.9 µs/call` (`2.3×`)** | **`2.30×` (`TheAI` `2.4×` faster)** |

### Skirmish AI Subsystem Speedup (Phase 4 vs Phase 5A+5B, `seed_origin_phase3`, Zero X-Ray)

| AI Subsystem | Phase 4 | **Phase 5A+5B (`v0.1.1`)** | Speedup |
|---|---:|---:|---:|
| **`TheAI::update` (All AI players total)** | `11.88 ms/tick` | **`4.95 ms/tick`** | **`2.40×`** |
| `AI.StrategyMgr (0x008D1020)` | `1.754 ms/AI` | **`0.583 ms/AI`** | **`3.01×`** (`0x8C8E60`: **`10.4×`**) |
| `AI.BuildMgr (0x008D7920)` | `0.708 ms/AI` | **`0.215 ms/AI`** | **`3.29×`** (`0x8C4FB0`: **`4.2×`**) |

### Live RA3BattleNet Match (Extreme Late-Game A/B Toggle)
Load: ~13,700 `UpdateModule`s, ~39,000 collision pairs (`Frame 4958` vs `Frame 4983`, running alongside RA3BattleNet `NativeDll.dll` with 41/41 hooks `OK`, 0 conflicts).

| Metric | `F8=OFF` (Frame 4958) | `F8=ON` (Phase 4, Frame 4983) | Speedup |
|---|---:|---:|---:|
| **RenderFPS / SimHz** | `3.6 FPS` / `1.8 Hz` | **`7.7 FPS`** / **`3.9 Hz`** | **`2.14×`** |
| `Coll.S1_Reset (0x00998010)` | `3.71 ms/tick` | **`0.69 ms/tick`** | **`5.4×`** |
| `Coll.S3_Narrow (0x009980E0)` | `155.95 ms/tick` | **`30.58 ms/tick`** | **`5.1×`** |
| `Logic.P3 + P4` (`UpdateModules`) | `204.95 ms/tick` | **`38.71 ms/tick`** | **`5.3×`** |
| `AIUpdate::update (0x007D9F10)` | `51.8 µs/call` | **`8.4 µs/call`** | **`6.2×`** |

---

## 3. Automated Live Shadow Determinism Self-Test

`engine/test_determinism.ps1` launches `ra3_1.12.game` with `RA3REVO_VERIFY=1` and verifies **every single skip, short-circuit, and fast-path live against the original vanilla functions byte-for-byte**:

- `AIUpdateInterface::onCollide` skips (`Mode0`, `Mode3`, `1A9Skip`, `Case2/3/4/6`, `GoalPass`)
- Direct `handleCollisionWithUnit (0x00786210)` argument parity
- `CrushCollide (0x007A34E0)` and dead-module (`0x007C8940`, `0x006D40E0`, `0x007CD250`) skips
- 5-core `Coll_Stage1_Reset (0x00998010)` bucket/state invariants
- `Squad70CAC0` (`0x0070CAC0`) predicate parity
- `Team::update` (`0x00842D90`) SSE2 fast-skip parity
- `0x0069D240` (`0x0069C160` short-circuit + `0x00690680` bool-only) parity
- 5-core AI tactical targeting (`0x008C8E60` / `0x0089BF30`) pointer-exact parity (`StratTgt`)
- `AIBuildMgr` template scoring (`0x008939C0`) bit-exact IEEE-754 float parity (`BldScore`)

**Run it yourself (recommended unified CLI — see [docs/TESTING.md](TESTING.md)):**
```powershell
python bench.py verify M2_LightAI M1_CollPileup
```
*(Or via legacy PowerShell script: `powershell -ExecutionPolicy Bypass -File engine\test_determinism.ps1 -SaveFile benchmarks\saves\seed_origin_phase3.RA3Skirmish -DurationSec 25`)*

Latest verified result (commit `9e2d561`, `v0.1.1`):
```text
[VERIFY] TotalChecks=11893323 | Mismatches=0 | Benign470=539907 | (..., StratTgt=27918, BldScore=610)
[PASS] 100% BIT-EXACT DETERMINISM VERIFIED: 11,893,323 live checks, 0 mismatches!
```

---

## 4. Rapid Hotkey Toggle Stress Test

Setting `RA3REVO_STRESS_TOGGLE=1` automatically toggles `F8` every 3 simulation frames and `F7` every 5 frames during heavy combat, validating live cache invalidation and fallback boundaries across all 4 `F7 × F8` combinations:
- `seed_origin_phase3.RA3Skirmish`: 75 live toggles, 0 crashes
- `stress_seed_origin.RA3Skirmish`: 100 live toggles, 0 crashes

---

## 5. Automated A/B Benchmark Runner (`engine/bench_auto.ps1`)

`engine/bench_auto.ps1` supports three modes:

- **Mode A — Vanilla Auto-Run**: Launches a `.RA3Skirmish` savegame, injects `RA3RevoEngine.dll`, captures telemetry for N seconds, closes cleanly, and archives CSV/log to `benchmarks\`:
  ```powershell
  powershell -ExecutionPolicy Bypass -File engine\bench_auto.ps1 -SaveFile benchmarks\saves\seed_origin_phase3.RA3Skirmish -DurationSec 20 -Tag my_run
  ```
- **Mode B — Corona Mod Attach (`-AttachOnly`)**: Waits for an already-running `ra3_1.12.game` launched by CoronaLauncher, injects, and captures N seconds without closing the game.
- **Mode C — Offline A/B Compare (`-ReportOnly ... -CompareWith ...`)**: Compares two archived CSVs and prints FPS, SimHz, and subsystem `%Wall` deltas.

---

## 6. Included Benchmark Savegames & Stress-Test Map Generator (`make_stress_map.py`)

All 4 reference `.RA3Skirmish` benchmark savegames are included directly in `benchmarks/saves/`:
- `benchmarks/saves/seed_origin_phase3.RA3Skirmish` — `M1_CollPileup` chokepoint collision stress (`RA3Revo_StressBench`)
- `benchmarks/saves/stress_seed_origin.RA3Skirmish` — `M1b_HeavySpawn` heavy wave spawn collision stress (`RA3Revo_StressBench`)
- `benchmarks/saves/m2_aibuild_seed.RA3Skirmish` — `M2_LightAI` 6-AI light-load regression guard (`RA3Revo_M2_AIBuildFull`)
- `benchmarks/saves/corona_pathxf_seed2.RA3Skirmish` — `M4_CoronaReal` Corona Mod 3.259 + PathXF dispersed late-game save (requires Corona Mod 3.259 & `[COR]冈格尼尔1.4_PathXF` map installed locally)

Before loading the 3 Vanilla savegames on a new machine, generate the corresponding custom benchmark maps from your local `MapsMultiplayer.big` via `make_stress_map.py` (backed by `ra3_map_io.py` for lossless RA3 `RefPack` / `CkMp` chunk I/O, zero redistributed EA map assets):
```powershell
python make_stress_map.py --preset all
```
This installs `RA3Revo_StressBench`, `RA3Revo_M2_AIBuildFull`, and `RA3Revo_M3_AIStratOpen` into `%APPDATA%\Red Alert 3\Maps\`:
- **`RA3Revo_StressBench`**: Grants all 6 players unlimited economy/power and periodically spawns heavy mixed combat waves with `TEAM_HUNT`, saturating RA3's engine (`15,000–20,000+ UpdateModule`s and `40,000–60,000+` collision pairs) within ~30–60 seconds.
- **`RA3Revo_M2_AIBuildFull` / `--ai-bench`**: Unlimited cash/power with zero script-spawned units, letting all 6 Brutal AIs build bases and teams organically.
