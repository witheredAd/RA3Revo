# Benchmarks & Automated Verification

All benchmarks below were run in the **same session** with the game window in the **foreground** (zero `RA3REVO_XRAY` overhead) on `ra3_1.12.game` (`-win -xres 800 -yres 600`), to eliminate laptop CPPC background-window boost skew.

---

## 1. Full 4-Way Benchmarks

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

## 2. Automated Live Shadow Determinism Self-Test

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

**Run it yourself:**
```powershell
powershell -ExecutionPolicy Bypass -File engine\test_determinism.ps1 -SaveFile benchmarks\seed_origin_phase3.RA3Skirmish -DurationSec 25
```

Latest verified result (commit `9e2d561`, `v0.1.1`):
```text
[VERIFY] TotalChecks=11893323 | Mismatches=0 | Benign470=539907 | (..., StratTgt=27918, BldScore=610)
[PASS] 100% BIT-EXACT DETERMINISM VERIFIED: 11,893,323 live checks, 0 mismatches!
```

---

## 3. Rapid Hotkey Toggle Stress Test

Setting `RA3REVO_STRESS_TOGGLE=1` automatically toggles `F8` every 3 simulation frames and `F7` every 5 frames during heavy combat, validating live cache invalidation and fallback boundaries across all 4 `F7 × F8` combinations:
- `seed_origin_phase3.RA3Skirmish`: 75 live toggles, 0 crashes
- `stress_seed_origin.RA3Skirmish`: 100 live toggles, 0 crashes

---

## 4. Automated A/B Benchmark Runner (`engine/bench_auto.ps1`)

`engine/bench_auto.ps1` supports three modes:

- **Mode A — Vanilla Auto-Run**: Launches a `.RA3Skirmish` savegame, injects `RA3RevoEngine.dll`, captures telemetry for N seconds, closes cleanly, and archives CSV/log to `benchmarks\`:
  ```powershell
  powershell -ExecutionPolicy Bypass -File engine\bench_auto.ps1 -SaveFile benchmarks\seed_origin_phase3.RA3Skirmish -DurationSec 20 -Tag my_run
  ```
- **Mode B — Corona Mod Attach (`-AttachOnly`)**: Waits for an already-running `ra3_1.12.game` launched by CoronaLauncher, injects, and captures N seconds without closing the game.
- **Mode C — Offline A/B Compare (`-ReportOnly ... -CompareWith ...`)**: Compares two archived CSVs and prints FPS, SimHz, and subsystem `%Wall` deltas.

---

## 5. Stress-Test Map Generator (`make_stress_map.py`)

`make_stress_map.py` (backed by `ra3_map_io.py` for lossless RA3 `RefPack` / `CkMp` chunk I/O) generates **`RA3Revo_StressBench`**, a 100% native-script vanilla 6-player stress-test map with zero Lua or mod-asset dependencies:
- Grants all 6 players unlimited economy/power
- Periodically spawns heavy mixed combat waves with `TEAM_HUNT`
- Saturates RA3's engine (`15,000–20,000+ UpdateModule`s and `40,000–60,000+` collision pairs) within ~30–60 seconds so anyone can create reproducible late-game stress savegames.
- Also supports `--ai-bench` to generate **`RA3Revo_AIBench`** (unlimited cash/power, zero script-spawned units, letting all 6 Brutal AIs build their own bases and teams).
