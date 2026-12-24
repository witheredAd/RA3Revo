# RA3 `.map` & Lua 4.0 Toolkit

In addition to the native C++ engine mod (`engine/`), RA3Revo includes standalone Python utilities for inspecting, patching, and generating Red Alert 3 `.map` files.

---

## 1. `ra3_map_io.py` — Lossless `.map` RefPack & Chunk I/O

Implements Red Alert 3's `RefPack` (`0x10FB` / `EAR` header) decompression/compression and `CkMp` chunk parser/serializer with round-trip integrity checks.

## 2. `patch_map.py` — Lua 4.0 Map Script Patcher

CLI utility for injecting custom Lua 4.0 scripts into existing `.map` files while preserving all map geometry, lighting, teams, and script chunks via RefPack round-trip verification.

Example experimental scripts live in `lua_patches/`:
- `lua_patches/dissident_fix.lua`
- `lua_patches/ai_commander_guard.lua`

## 3. `make_stress_map.py` — Native-Script Stress-Test Map Generator

Generates **`RA3Revo_StressBench`**, a 100% native-script vanilla 6-player stress-test map (zero Lua and zero mod-asset dependencies):
- Grants all 6 players unlimited economy/power
- Periodically spawns heavy mixed combat waves with `TEAM_HUNT`
- Saturates RA3's engine (`15,000–20,000+ UpdateModule`s and `40,000–60,000+` collision pairs) within ~30–60 seconds for reproducible benchmarking.
