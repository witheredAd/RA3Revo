"""Generate the RA3Revo_StressBench vanilla 6-player extreme performance stress-test map.

Extracts official 6P map `map_mp_6_feasel1` (Caldera of Chaos) from `MapsMultiplayer.big`,
injects 100% native RA3 1.12 WorldBuilder scripts (zero Lua / zero mod-asset dependencies),
and installs the result into `AppData\\Roaming\\Red Alert 3\\Maps\\RA3Revo_StressBench\\`.

What the stress map does automatically once a 6-player Skirmish match starts:
  1. One-shot init script (`RA3Revo_Init`):
     - Reveals the entire map for `<All Players>` (maximizes visibility & AI target scans).
     - Grants `$500,000` starting credits to `<All Players>` and `+10,000` base power to
       `Player_1..Player_6` so all Brutal AIs build continuously without economy/power stalls.
     - Spawns an immediate opening heavy mixed wave (12 units x 6 players = 72 units) at
       `Player_1_Start..Player_6_Start` and issues `TEAM_HUNT` across all 6 teams.
  2. Repeating wave script (`RA3Revo_Wave`, every 5 seconds):
     - Grants `+$50,000` credits to `<All Players>`.
     - Spawns 12 heavy vanilla combat units (Tech-3 tanks, Tech-1/amphibious vehicles,
       attack aircraft, and infantry) at each of the 6 start waypoints (72 units / 5s).
     - Issues `TEAM_HUNT` on `teamPlayer_1..teamPlayer_6` so armies continuously pathfind,
       engage, and saturate `UpdateModule`, `TheAI`, `PathfindSystem`, and collision/combat
       to ~15,000-20,000 active `UpdateModule`s within ~30-60 seconds.

Works identically in BOTH vanilla RA3 1.12 and Corona Mod.
"""

from __future__ import annotations

import argparse
import math
import os
import pathlib
import struct
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
from ra3_map_io import (
    Chunk,
    CkMpFile,
    find_script_subchunks_offset,
    parse_subchunks,
    read_u16_bytes,
    refpack_compress,
    refpack_decompress,
    serialize_subchunks,
)

def _detect_default_big() -> pathlib.Path:
    ra3_dir = os.environ.get("RA3_DIR")
    if ra3_dir:
        return pathlib.Path(ra3_dir) / "Data" / "MapsMultiplayer.big"
    for candidate in (
        pathlib.Path(r"D:\Electronic Arts\Red Alert 3\Data\MapsMultiplayer.big"),
        pathlib.Path(r"C:\Program Files (x86)\Electronic Arts\Red Alert 3\Data\MapsMultiplayer.big"),
    ):
        if candidate.exists():
            return candidate
    return pathlib.Path(r"C:\Program Files (x86)\Electronic Arts\Red Alert 3\Data\MapsMultiplayer.big")


DEFAULT_BIG = _detect_default_big()
DEFAULT_OUT_DIR = (
    pathlib.Path(os.environ.get("APPDATA", str(pathlib.Path.home() / "AppData" / "Roaming")))
    / "Red Alert 3"
    / "Maps"
    / "RA3Revo_StressBench"
)
SOURCE_PREFIX = r"data\maps\official\map_mp_6_feasel1\map_mp_6_feasel1"

# Purpose-built multi-map test suite presets:
#   m1-stress  : Caldera of Chaos (6P land chokepoint) + 72-unit waves -> Collision MT + SquadOpt + Pathfind
#   m2-aibuild : Archipelago/Island 6P (map_mp_6_feasel3, heavy water+land) -> AI BuildGrid + BldScore + HasObj + PwrAdv
#   m3-aistrat : Open multi-front 6P (map_mp_6_ssmith2, 660x660 open) -> AI StratTarget + Team SSE2 + Dispersed combat
MAP_PRESETS: dict[str, dict[str, object]] = {
    "m1-stress": {
        "name": "RA3Revo_StressBench",
        "source": r"data\maps\official\map_mp_6_feasel1\map_mp_6_feasel1",
        "ai_bench": False,
        "wave_interval": 5,
        "wave_scale": 1,
        "desc": "M1_CollPileup: 6P chokepoint wave stress (Collision MT, AI_OnColl, Crush, SquadOpt, Path 69C160/690680)",
    },
    "m2-aibuild": {
        "name": "RA3Revo_M2_AIBuildFull",
        "source": r"data\maps\official\map_mp_6_feasel3\map_mp_6_feasel3",
        "ai_bench": True,
        "wave_interval": 10,
        "wave_scale": 0,
        "desc": "M2_AIBuildFull: 6P island/water+land pure-AI build & expansion stress (BuildGrid 4E7950, BldScore, HasObj, PwrAdv)",
    },
    "m3-aistrat": {
        "name": "RA3Revo_M3_AIStratOpen",
        "source": r"data\maps\official\map_mp_6_ssmith2\map_mp_6_ssmith2",
        "ai_bench": True,
        "wave_interval": 10,
        "wave_scale": 0,
        "spread_spawns": False,
        "desc": "M3_AIStratOpen: 6P open multi-front pure-AI combat (AIStrat Target 8C8E60, Team SSE2, WeaponSet/FireWeap)",
    },
    "m3-open-combat": {
        "name": "RA3Revo_M3_OpenCombat",
        "source": r"data\maps\official\map_mp_6_ssmith2\map_mp_6_ssmith2",
        "ai_bench": False,
        "wave_interval": 10,
        "wave_scale": 1,
        "spread_spawns": True,
        "ring_count": 3,
        "desc": "M3_OpenCombat: 6P wide-open combat with 3 alternating spawn rings (216 unique waypoints, 30s per-point cooldown, zero birth overlap)",
    },
}

# 100% verified vanilla RA3 1.12 object templates (lowercase as written by WorldBuilder)
PLAYER_WAVES: list[tuple[str, str, list[str]]] = [
    (
        "Player_1/teamPlayer_1",
        "Player_1_Start",
        [
            "sovietantivehiclevehicletech3",  # Apocalypse Tank
            "sovietantivehiclevehicletech3",
            "sovietantivehiclevehicletech1",  # Hammer Tank
            "sovietantivehiclevehicletech1",
            "sovietantiinfantryvehicle",      # Sickle
            "sovietantiinfantryvehicle",
            "sovietantigroundaircraft",       # Twinblade
            "sovietantigroundaircraft",
            "sovietantiinfantryinfantry",     # Conscript
            "sovietantiinfantryinfantry",
            "sovietantivehicleinfantry",      # Flak Trooper
            "sovietantivehicleinfantry",
        ],
    ),
    (
        "Player_2/teamPlayer_2",
        "Player_2_Start",
        [
            "alliedantivehiclevehicletech3",  # Mirage Tank
            "alliedantivehiclevehicletech3",
            "alliedantivehiclevehicletech1",  # Guardian Tank
            "alliedantivehiclevehicletech1",
            "alliedantiinfantryvehicle",      # Riptide ACV (amphibious)
            "alliedantiinfantryvehicle",
            "alliedantigroundaircraft",       # Vindicator
            "alliedantigroundaircraft",
            "alliedantiinfantryinfantry",     # Peacekeeper
            "alliedantiinfantryinfantry",
            "alliedantivehicleinfantry",      # Javelin Soldier
            "alliedantivehicleinfantry",
        ],
    ),
    (
        "Player_3/teamPlayer_3",
        "Player_3_Start",
        [
            "japanantivehiclevehicletech3",   # King Oni
            "japanantivehiclevehicletech3",
            "japanantivehiclevehicletech1",   # Tsunami Tank (amphibious)
            "japanantivehiclevehicletech1",
            "japanantiinfantryvehicle",       # Mecha Tengu (amphibious/air)
            "japanantiinfantryvehicle",
            "sovietantigroundaircraft",       # Twinblade
            "alliedantigroundaircraft",       # Vindicator
            "japanantiinfantryinfantry",      # Imperial Warrior
            "japanantiinfantryinfantry",
            "japanantivehicleinfantry",       # Tankbuster
            "japanantivehicleinfantry",
        ],
    ),
    (
        "Player_4/teamPlayer_4",
        "Player_4_Start",
        [
            "sovietantivehiclevehicletech3",
            "sovietantivehiclevehicletech3",
            "sovietantivehiclevehicletech1",
            "sovietantivehiclevehicletech1",
            "sovietantiinfantryvehicle",
            "sovietantiinfantryvehicle",
            "sovietantigroundaircraft",
            "sovietantigroundaircraft",
            "sovietantiinfantryinfantry",
            "sovietantiinfantryinfantry",
            "sovietantivehicleinfantry",
            "sovietantivehicleinfantry",
        ],
    ),
    (
        "Player_5/teamPlayer_5",
        "Player_5_Start",
        [
            "alliedantivehiclevehicletech3",
            "alliedantivehiclevehicletech3",
            "alliedantivehiclevehicletech1",
            "alliedantivehiclevehicletech1",
            "alliedantiinfantryvehicle",
            "alliedantiinfantryvehicle",
            "alliedantigroundaircraft",
            "alliedantigroundaircraft",
            "alliedantiinfantryinfantry",
            "alliedantiinfantryinfantry",
            "alliedantivehicleinfantry",
            "alliedantivehicleinfantry",
        ],
    ),
    (
        "Player_6/teamPlayer_6",
        "Player_6_Start",
        [
            "japanantivehiclevehicletech3",
            "japanantivehiclevehicletech3",
            "japanantivehiclevehicletech1",
            "japanantivehiclevehicletech1",
            "japanantiinfantryvehicle",
            "japanantiinfantryvehicle",
            "sovietantigroundaircraft",
            "alliedantigroundaircraft",
            "japanantiinfantryinfantry",
            "japanantiinfantryinfantry",
            "japanantivehicleinfantry",
            "japanantivehicleinfantry",
        ],
    ),
]


def read_big_entries(big_path: pathlib.Path, targets: set[str]) -> dict[str, bytes]:
    want_lower = {t.lower(): t for t in targets}
    found: dict[str, bytes] = {}
    with big_path.open("rb") as f:
        magic, _size, count, _first = struct.unpack(">4sIII", f.read(16))
        if magic not in (b"BIGF", b"BIG4"):
            raise ValueError(f"Unsupported BIG magic: {magic!r}")
        for _ in range(count):
            off, sz = struct.unpack(">II", f.read(8))
            name = bytearray()
            while True:
                b = f.read(1)
                if not b or b == b"\x00":
                    break
                name.extend(b)
            nlow = name.decode("latin1").lower()
            if nlow in want_lower:
                pos = f.tell()
                f.seek(off)
                found[want_lower[nlow]] = f.read(sz)
                f.seek(pos)
                if len(found) == len(targets):
                    break
    missing = targets - set(found)
    if missing:
        raise FileNotFoundError(f"Missing entries in {big_path}: {sorted(missing)}")
    return found


def unpack_raw_refpack(data: bytes) -> bytes:
    """Decompress raw RefPack (0x10 0xFB or 0x80 0xFB) as stored inside RA3 .big files."""
    if len(data) >= 5 and data[1] == 0xFB:
        if data[0] & 0x80:
            usize = int.from_bytes(data[2:6], "big")
        else:
            usize = int.from_bytes(data[2:5], "big")
        return refpack_decompress(b"EAR\x00" + struct.pack("<I", usize) + data)
    return data


def ensure_string(ck: CkMpFile, s: str) -> int:
    if s in ck.str_to_id:
        return ck.str_to_id[s]
    next_sid = max(ck.id_to_str.keys(), default=0) + 1
    # WorldBuilder writes CkMp string table in strictly descending sid order (N, N-1, ..., 1)
    ck.strings.insert(0, (s, next_sid))
    ck.id_to_str[next_sid] = s
    ck.str_to_id[s] = next_sid
    return next_sid


def pack_u16_str(s: str) -> bytes:
    b = s.encode("latin1")
    return struct.pack("<H", len(b)) + b


def pack_param(ptype: int, pint: int = 0, pflt: float = 0.0, pstr: str = "") -> bytes:
    return struct.pack("<Iif", ptype, pint, pflt) + pack_u16_str(pstr)


def make_condition(ck: CkMpFile, cond_type: int, internal_name: str, params: list[bytes]) -> Chunk:
    cond_cid = ensure_string(ck, "Condition")
    name_sid = ensure_string(ck, internal_name)
    ikey = (name_sid << 8) | 0x03
    body = bytearray()
    body.extend(struct.pack("<III", cond_type, ikey, len(params)))
    for p in params:
        body.extend(p)
    # Condition v6 trailer: u32 enabled=1, u32 inverted=0
    body.extend(struct.pack("<II", 1, 0))
    return Chunk(cid=cond_cid, version=6, data=bytes(body))


def make_or_condition(ck: CkMpFile, conditions: list[Chunk]) -> Chunk:
    or_cid = ensure_string(ck, "OrCondition")
    return Chunk(cid=or_cid, version=1, data=serialize_subchunks(conditions))


def make_action(ck: CkMpFile, act_type: int, internal_name: str, params: list[bytes]) -> Chunk:
    act_cid = ensure_string(ck, "ScriptAction")
    name_sid = ensure_string(ck, internal_name)
    ikey = (name_sid << 8) | 0x03
    body = bytearray()
    body.extend(struct.pack("<III", act_type, ikey, len(params)))
    for p in params:
        body.extend(p)
    # ScriptAction v3 trailer: u32 enabled=1
    body.extend(struct.pack("<I", 1))
    return Chunk(cid=act_cid, version=3, data=bytes(body))


def make_script(
    ck: CkMpFile,
    name: str,
    actions: list[Chunk],
    *,
    is_active: bool = True,
    is_one_shot: bool = False,
    delay_eval_sec: int = 0,
    comment: str = "",
    conditions: list[Chunk] | None = None,
) -> Chunk:
    script_cid = ensure_string(ck, "Script")
    cond_list = conditions if conditions is not None else [make_condition(ck, 3, "CONDITION_TRUE", [])]
    or_cond = make_or_condition(ck, cond_list)

    body = bytearray()
    body.extend(pack_u16_str(name))
    body.extend(pack_u16_str(comment))
    body.extend(pack_u16_str(""))  # condition comment
    body.extend(pack_u16_str(""))  # action comment
    # Exact 22-byte Script v4 header verified across RA3 1.12 maps
    body.extend(
        struct.pack(
            "<BBBBBB I",
            1 if is_active else 0,
            1 if is_one_shot else 0,
            1,  # easy
            1,  # normal
            1,  # hard
            0,  # isSubroutine
            delay_eval_sec,
        )
    )
    body.extend(bytes.fromhex("000000000000010000010058"))
    body.extend(serialize_subchunks([or_cond, *actions]))
    return Chunk(cid=script_cid, version=4, data=bytes(body))


def _clone_waypoint_object(
    ck: CkMpFile,
    template_obj: Chunk,
    x: float,
    y: float,
    wp_name: str,
    wp_id: int,
) -> Chunk:
    """Clone a native `*Waypoints/Waypoint` Object chunk with new (x, y), uniqueID, waypointID, waypointName."""
    raw = template_obj.data
    pos = 20
    tlen = struct.unpack_from("<H", raw, pos)[0]
    pos += 2 + tlen
    n_props = struct.unpack_from("<H", raw, pos)[0]
    pos += 2

    out = bytearray()
    out.extend(struct.pack("<ffffI", float(x), float(y), 0.0, 0.0, 0))
    out.extend(raw[20 : 22 + tlen])
    out.extend(struct.pack("<H", n_props))

    for _ in range(n_props):
        key_raw = struct.unpack_from("<I", raw, pos)[0]
        pos += 4
        ptype = key_raw & 0xFF
        kname = ck.id_to_str.get(key_raw >> 8, "")
        out.extend(struct.pack("<I", key_raw))

        if ptype == 0:
            out.append(raw[pos])
            pos += 1
        elif ptype == 1:
            val = struct.unpack_from("<i", raw, pos)[0]
            pos += 4
            if kname == "waypointID":
                val = wp_id
            out.extend(struct.pack("<i", val))
        elif ptype == 2:
            out.extend(raw[pos : pos + 4])
            pos += 4
        elif ptype == 3:
            slen = struct.unpack_from("<H", raw, pos)[0]
            pos += 2
            sval = raw[pos : pos + slen]
            pos += slen
            if kname in ("uniqueID", "waypointName"):
                sval = wp_name.encode("latin1")
            out.extend(struct.pack("<H", len(sval)))
            out.extend(sval)
        elif ptype == 4:
            slen = struct.unpack_from("<H", raw, pos)[0]
            pos += 2
            out.extend(struct.pack("<H", slen))
            out.extend(raw[pos : pos + slen * 2])
            pos += slen * 2
        else:
            raise ValueError(f"Unsupported Dict prop type {ptype} in Waypoint Object")

    return Chunk(cid=template_obj.cid, version=template_obj.version, data=bytes(out))


def inject_spread_waypoints(ck: CkMpFile, per_player: int = 12) -> dict[str, list[str]]:
    """Place `per_player` widely-spaced, flat-ground spawn waypoints around each Player_N_Start."""
    hm = ck.get_chunk("HeightMapData")
    w, h, border = struct.unpack_from("<III", hm.data, 0)
    grid_bytes = hm.data[len(hm.data) - (w * h * 2) :]
    elev = struct.unpack(f"<{w * h}H", grid_bytes)

    obj_chunk = ck.get_chunk("ObjectsList")
    objs = parse_subchunks(obj_chunk.data)

    start_pos: dict[str, tuple[float, float]] = {}
    template_wp: Chunk | None = None
    max_wp_id = 0
    obstacles: list[tuple[float, float]] = []

    for o in objs:
        ox, oy, _oz, _ang = struct.unpack_from("<ffff", o.data, 0)
        tlen = struct.unpack_from("<H", o.data, 20)[0]
        tname = o.data[22 : 22 + tlen].decode("latin1", "ignore")
        if tname == "*Waypoints/Waypoint":
            pos = 22 + tlen
            n_props = struct.unpack_from("<H", o.data, pos)[0]
            pos += 2
            wname = ""
            for _ in range(n_props):
                key_raw = struct.unpack_from("<I", o.data, pos)[0]
                pos += 4
                ptype = key_raw & 0xFF
                kname = ck.id_to_str.get(key_raw >> 8, "")
                if ptype == 0:
                    pos += 1
                elif ptype == 1:
                    val = struct.unpack_from("<i", o.data, pos)[0]
                    pos += 4
                    if kname == "waypointID" and val > max_wp_id:
                        max_wp_id = val
                elif ptype == 2:
                    pos += 4
                elif ptype == 3:
                    slen = struct.unpack_from("<H", o.data, pos)[0]
                    pos += 2
                    sval = o.data[pos : pos + slen].decode("latin1", "ignore")
                    pos += slen
                    if kname == "waypointName":
                        wname = sval
                elif ptype == 4:
                    slen = struct.unpack_from("<H", o.data, pos)[0]
                    pos += 2 + slen * 2
            if wname.startswith("Player_") and wname.endswith("_Start"):
                start_pos[wname] = (ox, oy)
                if template_wp is None:
                    template_wp = o
        else:
            obstacles.append((ox, oy))

    if template_wp is None:
        raise ValueError("No Player_N_Start waypoint template found in ObjectsList")

    min_c = border + 14
    max_x = w - border - 14
    max_y = h - border - 14

    def is_flat_open(gx: int, gy: int, h0: int, max_slope: int, max_dh: int, min_obs: float) -> bool:
        if gx < min_c or gx >= max_x or gy < min_c or gy >= max_y:
            return False
        center_h = elev[gy * w + gx]
        if abs(center_h - h0) > max_dh:
            return False
        lo = hi = center_h
        for dy in range(-2, 3):
            row = (gy + dy) * w
            for dx in range(-2, 3):
                v = elev[row + gx + dx]
                if v < lo:
                    lo = v
                if v > hi:
                    hi = v
        if (hi - lo) > max_slope:
            return False
        wx, wy = gx * 10.0, gy * 10.0
        min_obs_sq = min_obs * min_obs
        for ox, oy in obstacles:
            dx = wx - ox
            dy = wy - oy
            if dx * dx + dy * dy < min_obs_sq:
                return False
        return True

    all_placed: list[tuple[float, float]] = list(start_pos.values())
    new_objs: list[Chunk] = []
    wp_map: dict[str, list[str]] = {}
    next_id = max_wp_id + 100

    for p_idx in range(1, 7):
        base_wp = f"Player_{p_idx}_Start"
        sx, sy = start_pos[base_wp]
        gx0 = max(min_c, min(max_x - 1, int(sx / 10.0)))
        gy0 = max(min_c, min(max_y - 1, int(sy / 10.0)))
        h0 = elev[gy0 * w + gx0]

        chosen: list[tuple[float, float]] = []
        for min_spacing, max_slope, max_dh, min_obs in (
            (170.0, 80, 180, 75.0),
            (145.0, 110, 240, 60.0),
            (120.0, 160, 320, 45.0),
            (95.0, 220, 420, 30.0),
        ):
            if len(chosen) >= per_player:
                break
            min_sp_sq = min_spacing * min_spacing
            for rad in range(180, 2100, 65):
                if len(chosen) >= per_player:
                    break
                steps = max(16, int((2.0 * math.pi * rad) / 140.0))
                for si in range(steps):
                    if len(chosen) >= per_player:
                        break
                    ang = (2.0 * math.pi * si) / steps + (p_idx * 0.37)
                    wx = sx + rad * math.cos(ang)
                    wy = sy + rad * math.sin(ang)
                    gx, gy = int(wx / 10.0), int(wy / 10.0)
                    if not is_flat_open(gx, gy, h0, max_slope, max_dh, min_obs):
                        continue
                    if any((wx - px) ** 2 + (wy - py) ** 2 < min_sp_sq for px, py in all_placed):
                        continue
                    chosen.append((wx, wy))
                    all_placed.append((wx, wy))

        names: list[str] = []
        for k, (wx, wy) in enumerate(chosen):
            nm = f"RA3Revo_P{p_idx}_Sp{k:02d}"
            new_objs.append(_clone_waypoint_object(ck, template_wp, wx, wy, nm, next_id))
            next_id += 1
            names.append(nm)
        if not names:
            names = [base_wp]
        wp_map[base_wp] = names

    obj_chunk.data = serialize_subchunks([*objs, *new_objs])
    min_pair = min(
        math.hypot(a[0] - b[0], a[1] - b[1])
        for i, a in enumerate(all_placed[len(start_pos) :])
        for b in all_placed[len(start_pos) + i + 1 :]
    ) if len(new_objs) >= 2 else 0.0
    print(f"      Injected {len(new_objs)} spread-out spawn waypoints ({per_player}/player, min spacing={min_pair:.1f} units)")
    return wp_map


def build_wave_actions(
    ck: CkMpFile,
    wave_scale: int = 1,
    spawn_waypoints: dict[str, list[str]] | None = None,
) -> list[Chunk]:
    acts: list[Chunk] = []
    wp_cursor: dict[str, int] = {}
    for _ in range(wave_scale):
        for team_name, wp_name, templates in PLAYER_WAVES:
            wps = spawn_waypoints.get(wp_name, [wp_name]) if spawn_waypoints else [wp_name]
            cur = wp_cursor.get(wp_name, 0)
            for tmpl in templates:
                target_wp = wps[cur % len(wps)]
                cur += 1
                acts.append(
                    make_action(
                        ck,
                        36,
                        "CREATE_UNNAMED_ON_TEAM_AT_WAYPOINT",
                        [
                            pack_param(15, pstr=tmpl),
                            pack_param(3, pstr=team_name),
                            pack_param(7, pstr=target_wp),
                        ],
                    )
                )
            wp_cursor[wp_name] = cur
    for team_name, _wp_name, _templates in PLAYER_WAVES:
        acts.append(make_action(ck, 53, "TEAM_HUNT", [pack_param(3, pstr=team_name)]))
    return acts


def inject_stress_scripts(
    ck: CkMpFile,
    wave_interval_sec: int = 5,
    wave_scale: int = 1,
    ai_bench: bool = False,
    spread_spawns: bool = False,
    oneshot_spawns: bool = False,
    ring_count: int = 1,
) -> None:
    rings = max(1, ring_count) if (spread_spawns and not ai_bench and not oneshot_spawns and wave_scale > 0) else 1
    units_per_player = len(PLAYER_WAVES[0][2]) * max(1, wave_scale)
    spawn_wps = (
        inject_spread_waypoints(ck, per_player=units_per_player * rings)
        if (spread_spawns and not ai_bench and wave_scale > 0)
        else None
    )

    # Verify strict 1-unit-per-waypoint uniqueness across all rings
    ring_wp_maps: list[dict[str, list[str]] | None] = []
    if spawn_wps is not None:
        used_wps: set[str] = set()
        for _team, base_wp, templates in PLAYER_WAVES:
            wps = spawn_wps.get(base_wp, [])
            need = len(templates) * wave_scale * rings
            if len(wps) < need:
                raise RuntimeError(f"Not enough unique flat waypoints for {base_wp}: got {len(wps)}, need {need}")
            for nm in wps[:need]:
                assert nm not in used_wps, f"Duplicate spawn waypoint {nm}"
                used_wps.add(nm)
        for r_idx in range(rings):
            rmap: dict[str, list[str]] = {}
            for _team, base_wp, templates in PLAYER_WAVES:
                stride = len(templates) * wave_scale
                rmap[base_wp] = spawn_wps[base_wp][r_idx * stride : (r_idx + 1) * stride]
            ring_wp_maps.append(rmap)
    else:
        ring_wp_maps = [None]

    # 1. One-shot initialization script
    init_actions: list[Chunk] = [
        make_action(ck, 183, "MAP_REVEAL_ALL_PERM", [pack_param(11, pstr="<All Players>")]),
        make_action(
            ck,
            128,
            "PLAYER_SET_MONEY",
            [pack_param(11, pstr="<All Players>"), pack_param(0, pint=500000)],
        ),
    ]
    for i in range(1, 7):
        init_actions.append(
            make_action(
                ck,
                128,
                "PLAYER_SET_MONEY",
                [pack_param(11, pstr=f"Player_{i}"), pack_param(0, pint=500000)],
            )
        )
        # IMPORTANT: Do NOT grant +10,000 base power in ai_bench, oneshot_spawns, or multi-ring mode!
        if not ai_bench and not oneshot_spawns and rings == 1:
            init_actions.append(
                make_action(
                    ck,
                    487,
                    "PLAYER_SET_BASE_POWER",
                    [pack_param(11, pstr=f"Player_{i}"), pack_param(0, pint=10000)],
                )
            )
    if not ai_bench and wave_scale > 0:
        init_actions.extend(build_wave_actions(ck, wave_scale=wave_scale, spawn_waypoints=ring_wp_maps[0]))

    scripts_to_add: list[Chunk] = []

    if rings >= 2:
        # Multi-ring round-robin via binary-verified native timer & script switches:
        #   TIMER_EXPIRED (cond 4, param type 4) + SET_TIMER (act 6, [type 4, type 0])
        #   ENABLE_SCRIPT (act 8, param type 2)  + DISABLE_SCRIPT (act 9, param type 2)
        timer_name = "RA3Revo_RingTimer"
        init_actions.append(
            make_action(ck, 6, "SET_TIMER", [pack_param(4, pstr=timer_name), pack_param(0, pint=wave_interval_sec)])
        )
        init_actions.append(make_action(ck, 8, "ENABLE_SCRIPT", [pack_param(2, pstr="RA3Revo_Wave_R1")]))
        scripts_to_add.append(
            make_script(
                ck,
                "RA3Revo_Init",
                init_actions,
                is_active=True,
                is_one_shot=True,
                delay_eval_sec=0,
                comment=f"RA3Revo OpenCombat init: reveal map, 500k cash, Ring 0 opening wave ({rings}-ring round-robin)",
            )
        )
        for r_idx in range(rings):
            cur_name = f"RA3Revo_Wave_R{r_idx}"
            nxt_name = f"RA3Revo_Wave_R{(r_idx + 1) % rings}"
            r_actions: list[Chunk] = [
                make_action(
                    ck,
                    129,
                    "PLAYER_GIVE_MONEY",
                    [pack_param(11, pstr=f"Player_{i}"), pack_param(0, pint=50000)],
                )
                for i in range(1, 7)
            ]
            r_actions.extend(build_wave_actions(ck, wave_scale=wave_scale, spawn_waypoints=ring_wp_maps[r_idx]))
            r_actions.append(
                make_action(ck, 6, "SET_TIMER", [pack_param(4, pstr=timer_name), pack_param(0, pint=wave_interval_sec)])
            )
            r_actions.append(make_action(ck, 9, "DISABLE_SCRIPT", [pack_param(2, pstr=cur_name)]))
            r_actions.append(make_action(ck, 8, "ENABLE_SCRIPT", [pack_param(2, pstr=nxt_name)]))
            cond_timer = make_condition(ck, 4, "TIMER_EXPIRED", [pack_param(4, pstr=timer_name)])
            scripts_to_add.append(
                make_script(
                    ck,
                    cur_name,
                    r_actions,
                    is_active=False,
                    is_one_shot=False,
                    delay_eval_sec=0,
                    comment=f"RA3Revo Ring {r_idx} wave every {wave_interval_sec * rings}s (staggered {wave_interval_sec}s)",
                    conditions=[cond_timer],
                )
            )
    else:
        init_script = make_script(
            ck,
            "RA3Revo_Init",
            init_actions,
            is_active=True,
            is_one_shot=True,
            delay_eval_sec=0,
            comment=(
                "RA3Revo AIBench init: reveal map, 500k cash (zero script units)"
                if ai_bench
                else (
                    "RA3Revo OpenCombat init: reveal map, 500k cash, 1-shot spread army (zero repeat spawns)"
                    if oneshot_spawns
                    else "RA3Revo StressBench init: reveal map, 500k cash, +10k power, opening wave"
                )
            ),
        )
        cash_grant = 100000 if (ai_bench or oneshot_spawns) else 50000
        wave_actions: list[Chunk] = [
            make_action(
                ck,
                129,
                "PLAYER_GIVE_MONEY",
                [pack_param(11, pstr=f"Player_{i}"), pack_param(0, pint=cash_grant)],
            )
            for i in range(1, 7)
        ]
        if not ai_bench and not oneshot_spawns and wave_scale > 0:
            wave_actions.extend(build_wave_actions(ck, wave_scale=wave_scale, spawn_waypoints=ring_wp_maps[0]))
        wave_script = make_script(
            ck,
            "RA3Revo_Wave",
            wave_actions,
            is_active=True,
            is_one_shot=False,
            delay_eval_sec=wave_interval_sec,
            comment=(
                f"RA3Revo cash refill every {wave_interval_sec}s (zero script unit spawns)"
                if (ai_bench or oneshot_spawns)
                else f"RA3Revo StressBench periodic wave every {wave_interval_sec}s"
            ),
        )
        scripts_to_add = [init_script, wave_script]

    # Attach scripts into Player 0 (Neutral) ScriptList inside PlayerScriptsList
    psl = ck.get_chunk("PlayerScriptsList")
    slists = parse_subchunks(psl.data)
    if not slists:
        raise ValueError("PlayerScriptsList contains no ScriptList subchunks")

    existing_p0 = parse_subchunks(slists[0].data)
    slists[0] = Chunk(
        cid=slists[0].cid,
        version=slists[0].version,
        data=serialize_subchunks([*existing_p0, *scripts_to_add]),
    )
    psl.data = serialize_subchunks(slists)


def verify_map(map_path: pathlib.Path) -> None:
    comp = map_path.read_bytes()
    raw = refpack_decompress(comp)
    ck = CkMpFile.from_bytes(raw)
    assert ck.to_bytes() == raw, "CkMp round-trip mismatch!"

    # Verify strictly descending string table order (required by RA3 DataChunkInput)
    sids = [sid for _, sid in ck.strings]
    assert sids == sorted(sids, reverse=True), "String table must be strictly descending!"
    print(f"  Verified string table: {len(ck.strings)} entries, strictly descending ({sids[0]}..{sids[-1]})")
    psl = ck.get_chunk("PlayerScriptsList")
    slists = parse_subchunks(psl.data)
    p0_scripts = parse_subchunks(slists[0].data)
    valid = {ck.str_to_id[k] for k in ("OrCondition", "ScriptAction") if k in ck.str_to_id}
    assert len(p0_scripts) >= 2, f"Expected >=2 scripts in Player 0, got {len(p0_scripts)}"
    for sc in p0_scripts:
        assert ck.id_to_str[sc.cid] == "Script"
        nm_b, p = read_u16_bytes(sc.data, 0)
        for _ in range(3):
            _, p = read_u16_bytes(sc.data, p)
        off = find_script_subchunks_offset(sc.data, valid, p)
        assert off == p + 22, f"Script header offset mismatch: {off} vs {p + 22}"
        subs = parse_subchunks(sc.data, off)
        n_or = sum(1 for x in subs if ck.id_to_str[x.cid] == "OrCondition")
        n_act = sum(1 for x in subs if ck.id_to_str[x.cid] == "ScriptAction")
        print(
            f"  Verified script {nm_b.decode('latin1')!r}: "
            f"active={sc.data[p]} oneShot={sc.data[p+1]} delay={struct.unpack_from('<I', sc.data, p+6)[0]}s "
            f"orConds={n_or} actions={n_act}"
        )


def build_one_map(
    big_path: pathlib.Path,
    source_prefix: str,
    out_dir: pathlib.Path,
    *,
    ai_bench: bool,
    wave_interval: int,
    wave_scale: int,
    spread_spawns: bool = False,
    oneshot_spawns: bool = False,
    ring_count: int = 1,
) -> None:
    t0 = time.time()
    map_entry = f"{source_prefix}.map"
    tga_entry = f"{source_prefix}.tga"
    art_entry = f"{source_prefix}_art.tga"

    print(f"[1/4] Extracting base 6P map ({source_prefix.split(chr(92))[-1]}) from {big_path} ...")
    entries = read_big_entries(big_path, {map_entry, tga_entry, art_entry})
    d1 = unpack_raw_refpack(entries[map_entry])
    raw_ckmp = refpack_decompress(d1)
    ck = CkMpFile.from_bytes(raw_ckmp)
    print(f"      Base map unpacked: {len(raw_ckmp):,} bytes, {len(ck.strings)} strings, {len(ck.chunks)} chunks")

    if ai_bench:
        print(f"[2/4] Injecting native vanilla RA3 AIBench scripts (cash refill every {wave_interval}s, zero script units) ...")
    elif oneshot_spawns:
        print(
            f"[2/4] Injecting native vanilla RA3 OpenCombat scripts "
            f"(1-shot spread army={72 * wave_scale} units on unique waypoints, cash refill every {wave_interval}s, ZERO repeat spawns) ..."
        )
    elif spread_spawns and ring_count >= 2:
        print(
            f"[2/4] Injecting native vanilla RA3 OpenCombat scripts "
            f"({ring_count} alternating rings x {72 * wave_scale} units = {72 * wave_scale * ring_count} unique waypoints, "
            f"every {wave_interval}s -> {wave_interval * ring_count}s per-point cooldown) ..."
        )
    else:
        print(f"[2/4] Injecting native vanilla RA3 stress scripts (interval={wave_interval}s, scale={wave_scale}x = {72 * wave_scale} units/wave) ...")
    inject_stress_scripts(
        ck,
        wave_interval_sec=wave_interval,
        wave_scale=wave_scale,
        ai_bench=ai_bench,
        spread_spawns=spread_spawns,
        oneshot_spawns=oneshot_spawns,
        ring_count=ring_count,
    )

    print("[3/4] Serializing & RefPack-compressing map + preview TGA assets ...")
    out_dir.mkdir(parents=True, exist_ok=True)
    map_name = out_dir.name
    map_out = out_dir / f"{map_name}.map"
    tga_out = out_dir / f"{map_name}.tga"
    art_out = out_dir / f"{map_name}_art.tga"

    new_raw = ck.to_bytes()
    comp_map = refpack_compress(new_raw)
    map_out.write_bytes(comp_map)
    tga_out.write_bytes(unpack_raw_refpack(entries[tga_entry]))
    art_out.write_bytes(unpack_raw_refpack(entries[art_entry]))

    print(
        f"      Wrote {map_out} ({len(comp_map):,} bytes compressed, {len(new_raw):,} bytes raw)\n"
        f"      Wrote {tga_out.name} ({tga_out.stat().st_size:,} bytes) & {art_out.name} ({art_out.stat().st_size:,} bytes)"
    )

    print("[4/4] Running lossless round-trip & script parse verification ...")
    verify_map(map_out)
    print(f"DONE in {time.time() - t0:.2f}s! Map installed at: {out_dir}\n")


def main() -> None:
    ap = argparse.ArgumentParser(description="Generate RA3Revo vanilla 6P purpose-built benchmark maps.")
    ap.add_argument("--big", type=pathlib.Path, default=DEFAULT_BIG)
    ap.add_argument("--out-dir", type=pathlib.Path, default=None)
    ap.add_argument(
        "--preset",
        choices=[*MAP_PRESETS.keys(), "all"],
        default=None,
        help="Generate a purpose-built benchmark map preset (m1-stress, m2-aibuild, m3-aistrat, or all).",
    )
    ap.add_argument("--ai-bench", action="store_true", help="Legacy alias: generate RA3Revo_AIBench on map_mp_6_feasel1")
    ap.add_argument("--wave-interval", type=int, default=None, help="Seconds between waves/refills (default 5, or 10 for --ai-bench)")
    ap.add_argument("--wave-scale", type=int, default=1, help="Multiplier for units per wave (default 1 = 72 units)")
    ap.add_argument("--spread-spawns", action="store_true", help="Spread spawns across unique flat-ground waypoints (1 unit/waypoint) to avoid overlap")
    ap.add_argument("--oneshot-spawns", action="store_true", help="Spawn initial spread army once at match start only (periodic script only refills cash)")
    ap.add_argument("--rings", type=int, default=None, help="Number of alternating spread-spawn rings (e.g. 3 -> 216 waypoints, 3x cooldown)")
    args = ap.parse_args()

    if args.preset is not None:
        keys = list(MAP_PRESETS.keys()) if args.preset == "all" else [args.preset]
        for k in keys:
            cfg = MAP_PRESETS[k]
            print(f"=== Preset [{k}]: {cfg['desc']} ===")
            out_dir = args.out_dir if (args.out_dir and len(keys) == 1) else (DEFAULT_OUT_DIR.parent / str(cfg["name"]))
            build_one_map(
                args.big,
                str(cfg["source"]),
                out_dir,
                ai_bench=bool(cfg["ai_bench"]),
                wave_interval=args.wave_interval if args.wave_interval is not None else int(cfg["wave_interval"]),
                wave_scale=args.wave_scale if (args.wave_scale != 1 or not cfg["ai_bench"]) else int(cfg["wave_scale"]),
                spread_spawns=bool(cfg.get("spread_spawns", False)) or args.spread_spawns,
                oneshot_spawns=bool(cfg.get("oneshot_spawns", False)) or args.oneshot_spawns,
                ring_count=args.rings if args.rings is not None else int(cfg.get("ring_count", 1)),
            )
        return

    out_dir = args.out_dir or (DEFAULT_OUT_DIR.parent / ("RA3Revo_AIBench" if args.ai_bench else "RA3Revo_StressBench"))
    wave_interval = args.wave_interval if args.wave_interval is not None else (10 if args.ai_bench else 5)
    build_one_map(
        args.big,
        SOURCE_PREFIX,
        out_dir,
        ai_bench=args.ai_bench,
        wave_interval=wave_interval,
        wave_scale=args.wave_scale,
        spread_spawns=args.spread_spawns,
        oneshot_spawns=args.oneshot_spawns,
        ring_count=args.rings if args.rings is not None else 1,
    )


if __name__ == "__main__":
    main()
