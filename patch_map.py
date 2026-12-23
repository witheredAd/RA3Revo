"""RA3Revo PathXF Map Patcher CLI.

Applies surgical, lossless script-only patches to RA3 Corona PathXF maps:
  1. Fixes RunEffect_Dissident ("全场大乱斗") freeze by excluding structures/immobile/boss,
     prioritizing frontline mobile combat units (capped), slicing across frames, and adding cooldown.
  2. Disables buggy zero-priority actions in "AI优先索敌" (if present).
  3. Injects "AI指挥官守护" Lua script (strictly non-human Player_1..8):
       - Restores default automatic enemy prioritization for AI commanders
       - Pulls AI production/economy buildings & Empire eggs built inside live enemy ground tower range
         back to a safe position behind the danger line (auto-lifts once those towers are destroyed)
       - Dispatches long-idle / hoarded AI combat units (covering BOTH PlyrCreeps & PlyrCivilian)
         with base-defense priority first, then frontline hunt/attack, and frees ground units
         physically wedged between friendly structures.

Does NOT modify terrain, pre-placed map objects, or enemy wave spawn counts/caps.
"""

from __future__ import annotations

import argparse
import pathlib
import re
import shutil
import struct
import sys

from ra3_map_io import (
    Chunk,
    CkMpFile,
    decode_map_str,
    find_script_subchunks_offset,
    parse_subchunks,
    read_u16_bytes,
    refpack_compress,
    refpack_decompress,
    serialize_subchunks,
)

PATCH_DIR = pathlib.Path(__file__).resolve().parent / "lua_patches"

DISSIDENT_ORIG_PATTERN = re.compile(
    r"RunEffect_Dissident\s*=\s*function\s*\(\s*playerName\s*,\s*data\s*\).*?^end\r?$",
    re.MULTILINE | re.DOTALL,
)


def lint_lua40(code: str, label: str) -> None:
    """Catch common Lua 5.x syntax constructs that fail in RA3's Lua 4.0 VM."""
    errors: list[str] = []
    for lineno, line in enumerate(code.splitlines(), 1):
        # strip comments
        s = re.sub(r"--.*$", "", line)
        # strip string literals
        s = re.sub(r'"[^"\\]*(?:\\.[^"\\]*)*"', '""', s)
        s = re.sub(r"'[^'\\]*(?:\\.[^'\\]*)*'", "''", s)
        if re.search(r"(?<![A-Za-z0-9_])#[A-Za-z_(]", s):
            errors.append(f"{label}:L{lineno}: Lua 5.x '#' length operator (use getn())")
        if re.search(r"\b(pairs|ipairs)\s*\(", s):
            errors.append(f"{label}:L{lineno}: Lua 5.x pairs/ipairs (use next())")
        if re.search(r"\b(math|string|table)\.", s):
            errors.append(f"{label}:L{lineno}: Lua 5.x stdlib prefix math./string./table.")
        if "!=" in s:
            errors.append(f"{label}:L{lineno}: C-style '!=' (use '~=')")
        if re.search(r"\bcontinue\b", s):
            errors.append(f"{label}:L{lineno}: unsupported 'continue' keyword")
        if re.search(r"\bfor\s+[A-Za-z_]", s):
            errors.append(f"{label}:L{lineno}: avoid 'for' loops (use 'while' for Lua 4.0 safety)")
    if errors:
        raise ValueError("Lua 4.0 lint failed:\n" + "\n".join(errors))


def replace_lua_in_script_action(action_data: bytes, new_lua_code: str) -> bytes:
    """Replace arg0 string payload inside a DEBUG_MESSAGE_BOX ScriptAction chunk."""
    tid, nid, nargs = struct.unpack_from("<iIi", action_data, 0)
    if nargs < 1:
        raise ValueError("ScriptAction has no args")
    atype, ival, fval, slen = struct.unpack_from("<iifH", action_data, 12)
    str_end = 12 + 14 + slen
    trailing = action_data[str_end:]
    new_bytes = new_lua_code.encode("utf-8")
    if len(new_bytes) > 65535:
        raise ValueError(f"Lua script exceeds uint16 limit: {len(new_bytes)} bytes")
    return (
        struct.pack("<iIi", tid, nid, nargs)
        + struct.pack("<iifH", atype, ival, fval, len(new_bytes))
        + new_bytes
        + trailing
    )


def extract_lua_from_script_action(action_data: bytes) -> str | None:
    if len(action_data) < 26:
        return None
    _tid, _nid, nargs = struct.unpack_from("<iIi", action_data, 0)
    if nargs < 1:
        return None
    atype, _ival, _fval, slen = struct.unpack_from("<iifH", action_data, 12)
    if atype != 10 or 26 + slen > len(action_data):
        return None
    raw_str = action_data[26 : 26 + slen]
    if b"#!ra3luabridge" in raw_str[:64]:
        return decode_map_str(raw_str)
    return None


def clone_lua_script_chunk(template_script_data: bytes, script_cid_set: set[int], action_cid: int, new_name: str, new_lua_code: str) -> bytes:
    """Clone an existing active-once Lua Script chunk, replacing its name and Lua code."""
    pos = 0
    _old_name, pos = read_u16_bytes(template_script_data, pos)
    comment_b, pos = read_u16_bytes(template_script_data, pos)
    cond_comment_b, pos = read_u16_bytes(template_script_data, pos)
    act_comment_b, pos = read_u16_bytes(template_script_data, pos)
    sub_off = find_script_subchunks_offset(template_script_data, script_cid_set, pos)
    if sub_off is None:
        raise ValueError("Could not locate subchunks in template Lua Script")

    flags_block = bytearray(template_script_data[pos:sub_off])
    # Ensure active=1, deactivateUponSuccess=1, subroutine=0
    flags_block[0] = 1
    flags_block[1] = 1

    subchunks = parse_subchunks(template_script_data, sub_off)
    new_subs: list[Chunk] = []
    replaced = False
    for sc in subchunks:
        if sc.cid == action_cid and not replaced and extract_lua_from_script_action(sc.data) is not None:
            new_subs.append(Chunk(cid=sc.cid, version=sc.version, data=replace_lua_in_script_action(sc.data, new_lua_code)))
            replaced = True
        else:
            new_subs.append(sc)
    if not replaced:
        raise ValueError("Template script did not contain a #!ra3luabridge ScriptAction")

    name_b = new_name.encode("utf-8")
    header = (
        struct.pack("<H", len(name_b)) + name_b
        + struct.pack("<H", len(comment_b)) + comment_b
        + struct.pack("<H", len(cond_comment_b)) + cond_comment_b
        + struct.pack("<H", len(act_comment_b)) + act_comment_b
        + bytes(flags_block)
    )
    return header + serialize_subchunks(new_subs)


def disable_script_active_flag(script_data: bytes) -> bytes:
    """Set Script.active = 0 while preserving every other byte verbatim."""
    pos = 0
    for _ in range(4):
        _, pos = read_u16_bytes(script_data, pos)
    buf = bytearray(script_data)
    buf[pos] = 0
    return bytes(buf)


def patch_ckmp(ck: CkMpFile, dissident_code: str, guard_code: str, disable_ai_prio: bool = True) -> dict[str, object]:
    stats: dict[str, object] = {
        "dissident_patched": False,
        "ai_prio_disabled": False,
        "guard_injected": False,
        "guard_updated": False,
    }

    cid_script = ck.str_to_id["Script"]
    cid_group = ck.str_to_id["ScriptGroup"]
    cid_action = ck.str_to_id["ScriptAction"]
    script_sub_cids = {
        ck.str_to_id[k]
        for k in ("OrCondition", "ScriptAction", "ScriptActionFalse")
        if k in ck.str_to_id
    }
    group_sub_cids = {cid_script, cid_group}

    psl_chunk = ck.get_chunk("PlayerScriptsList")
    script_lists = parse_subchunks(psl_chunk.data)
    if not script_lists:
        raise ValueError("PlayerScriptsList is empty")

    template_lua_script: Chunk | None = None
    guard_script_name = "RA3Revo_AI指挥官守护"

    def process_script(ch: Chunk) -> Chunk:
        nonlocal template_lua_script
        name_b, pos = read_u16_bytes(ch.data, 0)
        sname = decode_map_str(name_b)

        # 1. Disable buggy "AI优先索敌" script if it sets Player_* priority to 0
        if disable_ai_prio and sname == "AI优先索敌":
            if b"Player_" in ch.data:
                stats["ai_prio_disabled"] = True
                return Chunk(cid=ch.cid, version=ch.version, data=disable_script_active_flag(ch.data))

        # Locate subchunks
        p2 = pos
        for _ in range(3):
            _, p2 = read_u16_bytes(ch.data, p2)
        sub_off = find_script_subchunks_offset(ch.data, script_sub_cids, p2)
        if sub_off is None:
            return ch

        subs = parse_subchunks(ch.data, sub_off)
        changed = False
        new_subs: list[Chunk] = []

        for sc in subs:
            if sc.cid == cid_action:
                lua_txt = extract_lua_from_script_action(sc.data)
                if lua_txt is not None:
                    # Save a clean template (preferably 66AI单位分配 or any active-once Lua script)
                    if template_lua_script is None or sname == "66AI单位分配":
                        template_lua_script = ch

                    # Update already-injected guard script if re-patching
                    if sname == guard_script_name:
                        new_subs.append(
                            Chunk(cid=sc.cid, version=sc.version, data=replace_lua_in_script_action(sc.data, guard_code))
                        )
                        stats["guard_updated"] = True
                        changed = True
                        continue

                    # 2. Patch RunEffect_Dissident inside 欢愉笑点
                    if "RunEffect_Dissident" in lua_txt and "EMOTION_DISSIDENT" in lua_txt:
                        if not DISSIDENT_ORIG_PATTERN.search(lua_txt):
                            raise ValueError(f"Found RunEffect_Dissident in {sname!r} but regex did not match")
                        # Match line ending style of the script
                        eol = "\r\n" if "\r\n" in lua_txt else "\n"
                        replacement = dissident_code.replace("\r\n", "\n").replace("\n", eol).rstrip()
                        patched_lua = DISSIDENT_ORIG_PATTERN.sub(lambda _m: replacement, lua_txt, count=1)
                        new_subs.append(
                            Chunk(cid=sc.cid, version=sc.version, data=replace_lua_in_script_action(sc.data, patched_lua))
                        )
                        stats["dissident_patched"] = True
                        changed = True
                        continue

            new_subs.append(sc)

        if changed:
            return Chunk(cid=ch.cid, version=ch.version, data=ch.data[:sub_off] + serialize_subchunks(new_subs))
        return ch

    def process_group(ch: Chunk) -> Chunk:
        name_b, pos = read_u16_bytes(ch.data, 0)
        gname = decode_map_str(name_b)
        sub_off = find_script_subchunks_offset(ch.data, group_sub_cids, pos)
        if sub_off is None:
            return ch
        items = parse_subchunks(ch.data, sub_off)
        new_items: list[Chunk] = []
        for it in items:
            if it.cid == cid_script:
                new_items.append(process_script(it))
            elif it.cid == cid_group:
                new_items.append(process_group(it))
            else:
                new_items.append(it)

        # Inject AI Commander Guard into 模拟宇宙 group right at the end (after 66AI单位分配 & 主循环)
        if (
            not stats["guard_injected"]
            and not stats["guard_updated"]
            and ("模拟宇宙" in gname)
            and template_lua_script is not None
        ):
            guard_data = clone_lua_script_chunk(
                template_lua_script.data, script_sub_cids, cid_action, guard_script_name, guard_code
            )
            new_items.append(Chunk(cid=cid_script, version=template_lua_script.version, data=guard_data))
            stats["guard_injected"] = True

        return Chunk(cid=ch.cid, version=ch.version, data=ch.data[:sub_off] + serialize_subchunks(new_items))

    # Process ScriptList #0 (main scripts)
    sl0 = script_lists[0]
    top_items = parse_subchunks(sl0.data)
    new_top: list[Chunk] = []
    for it in top_items:
        if it.cid == cid_script:
            new_top.append(process_script(it))
        elif it.cid == cid_group:
            new_top.append(process_group(it))
        else:
            new_top.append(it)

    # Fallback: if map didn't have a 模拟宇宙 group, inject at top-level of ScriptList #0
    if not stats["guard_injected"] and not stats["guard_updated"] and template_lua_script is not None:
        guard_data = clone_lua_script_chunk(
            template_lua_script.data, script_sub_cids, cid_action, guard_script_name, guard_code
        )
        new_top.append(Chunk(cid=cid_script, version=template_lua_script.version, data=guard_data))
        stats["guard_injected"] = True

    script_lists[0] = Chunk(cid=sl0.cid, version=sl0.version, data=serialize_subchunks(new_top))
    psl_chunk.data = serialize_subchunks(script_lists)
    return stats


def patch_map_folder(src_dir: pathlib.Path, dst_dir: pathlib.Path) -> dict[str, object]:
    src_maps = list(src_dir.glob("*.map"))
    if not src_maps:
        raise FileNotFoundError(f"No .map file found in {src_dir}")
    src_map = src_maps[0]

    dissident_code = (PATCH_DIR / "dissident_fix.lua").read_text(encoding="utf-8")
    guard_code = (PATCH_DIR / "ai_commander_guard.lua").read_text(encoding="utf-8")
    lint_lua40(dissident_code, "dissident_fix.lua")
    lint_lua40(guard_code, "ai_commander_guard.lua")

    raw = refpack_decompress(src_map.read_bytes())
    ck = CkMpFile.from_bytes(raw)
    stats = patch_ckmp(ck, dissident_code, guard_code)

    new_raw = ck.to_bytes()
    # Verify CkMp structural integrity before compressing
    CkMpFile.from_bytes(new_raw)

    new_comp = refpack_compress(new_raw)
    # Verify RefPack lossless round-trip
    if refpack_decompress(new_comp) != new_raw:
        raise RuntimeError("RefPack post-compression verification failed!")

    dst_dir.mkdir(parents=True, exist_ok=True)
    dst_name = dst_dir.name
    dst_map = dst_dir / f"{dst_name}.map"
    dst_map.write_bytes(new_comp)

    # Copy art TGA & optional map.str (do NOT copy stale BattleNet map.ini cache)
    src_stem = src_map.stem
    src_tga = src_dir / f"{src_stem}_art.tga"
    if src_tga.exists():
        shutil.copy2(src_tga, dst_dir / f"{dst_name}_art.tga")
    src_str = src_dir / "map.str"
    if src_str.exists():
        shutil.copy2(src_str, dst_dir / "map.str")

    stats["src_map"] = str(src_map)
    stats["dst_map"] = str(dst_map)
    stats["orig_size"] = src_map.stat().st_size
    stats["new_size"] = dst_map.stat().st_size
    return stats


def main() -> int:
    parser = argparse.ArgumentParser(description="Patch RA3 Corona PathXF map scripts safely.")
    parser.add_argument("src_dir", type=pathlib.Path, help="Source map directory")
    parser.add_argument("dst_dir", type=pathlib.Path, help="Destination map directory (new copy)")
    args = parser.parse_args()

    stats = patch_map_folder(args.src_dir, args.dst_dir)
    print("=== Patch Summary ===")
    for k, v in stats.items():
        print(f"  {k}: {v}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
