"""Lossless Red Alert 3 (.map) RefPack & CkMp binary I/O utilities."""

from __future__ import annotations

import pathlib
import struct
from dataclasses import dataclass, field


def refpack_decompress(data: bytes) -> bytes:
    """Decompress an EA EAR\\x00 + RefPack compressed RA3 .map file."""
    if data[:4] == b"CkMp":
        return data
    if data[:4] != b"EAR\x00":
        raise ValueError(f"Unsupported map header: {data[:4]!r}")

    uncomp_size = struct.unpack_from("<I", data, 4)[0]
    pos = 8
    flags = data[pos]
    magic = data[pos + 1]
    if magic != 0xFB:
        raise ValueError(f"Invalid RefPack magic byte: {magic:#x}")
    pos += 2

    if flags & 0x80:
        header_size = int.from_bytes(data[pos : pos + 4], "big")
        pos += 4
    else:
        header_size = int.from_bytes(data[pos : pos + 3], "big")
        pos += 3
    if flags & 0x01:
        pos += 4 if (flags & 0x80) else 3

    out = bytearray()
    n = len(data)
    while pos < n:
        b0 = data[pos]
        pos += 1
        if b0 < 0x80:
            b1 = data[pos]
            pos += 1
            plain = b0 & 0x03
            copy_len = ((b0 & 0x1C) >> 2) + 3
            offset = ((b0 & 0x60) << 3) + b1 + 1
        elif b0 < 0xC0:
            b1 = data[pos]
            b2 = data[pos + 1]
            pos += 2
            plain = (b1 & 0xC0) >> 6
            copy_len = (b0 & 0x3F) + 4
            offset = ((b1 & 0x3F) << 8) + b2 + 1
        elif b0 < 0xE0:
            b1 = data[pos]
            b2 = data[pos + 1]
            b3 = data[pos + 2]
            pos += 3
            plain = b0 & 0x03
            copy_len = ((b0 & 0x0C) << 6) + b3 + 5
            offset = ((b0 & 0x10) << 12) + (b1 << 8) + b2 + 1
        elif b0 < 0xFC:
            plain = ((b0 & 0x1F) + 1) * 4
            copy_len = 0
            offset = 0
        else:
            plain = b0 & 0x03
            if plain:
                out.extend(data[pos : pos + plain])
                pos += plain
            break

        if plain:
            out.extend(data[pos : pos + plain])
            pos += plain
        if copy_len:
            if copy_len <= offset:
                start = len(out) - offset
                out.extend(out[start : start + copy_len])
            else:
                for _ in range(copy_len):
                    out.append(out[-offset])

    if len(out) != uncomp_size or len(out) != header_size:
        raise ValueError(
            f"Decompressed size mismatch: got {len(out)}, expected {uncomp_size}/{header_size}"
        )
    return bytes(out)


def refpack_compress(raw: bytes) -> bytes:
    """Compress raw CkMp bytes into EAR\\x00 + RefPack format.

    Uses a fast LZ77 hash-table matcher producing standard RefPack opcodes
    (2-byte short, 3-byte medium, 4-byte long, 1-byte literal runs, and stop).
    """
    n = len(raw)
    out = bytearray()
    out.extend(b"EAR\x00")
    out.extend(struct.pack("<I", n))
    if n < 0x1000000:
        out.append(0x10)
        out.append(0xFB)
        out.extend(n.to_bytes(3, "big"))
    else:
        out.append(0x80)
        out.append(0xFB)
        out.extend(n.to_bytes(4, "big"))

    # Hash table mapping 3-byte prefix -> most recent position (and 1-step chain for speed+ratio)
    ht_size = 1 << 16
    ht_mask = ht_size - 1
    head = [-1] * ht_size
    prev = [-1] * n

    def emit_literals(start: int, length: int) -> None:
        while length >= 4:
            chunks = min(length // 4, 28)  # max (0xFB - 0xE0 + 1)*4 = 28*4 = 112
            byte_len = chunks * 4
            out.append(0xE0 + (chunks - 1))
            out.extend(raw[start : start + byte_len])
            start += byte_len
            length -= byte_len

    mv = memoryview(raw)
    lit_start = 0
    pos = 0
    max_window = 131072  # 0x20000 (17-bit offset + 1)

    while pos + 3 <= n:
        h = ((raw[pos] << 10) ^ (raw[pos + 1] << 5) ^ raw[pos + 2]) & ht_mask
        cand = head[h]
        prev[pos] = cand
        head[h] = pos

        best_len = 0
        best_dist = 0
        steps = 0
        limit_len = min(1028, n - pos)

        while cand >= 0 and pos - cand <= max_window and steps < 12:
            if (
                raw[cand] == raw[pos]
                and raw[cand + 1] == raw[pos + 1]
                and raw[cand + 2] == raw[pos + 2]
            ):
                dist = pos - cand
                # Fast length scan
                mlen = 3
                if best_len >= 3 and best_len < limit_len and raw[cand + best_len] != raw[pos + best_len]:
                    cand = prev[cand]
                    steps += 1
                    continue
                while mlen + 8 <= limit_len and mv[cand + mlen : cand + mlen + 8] == mv[pos + mlen : pos + mlen + 8]:
                    mlen += 8
                while mlen < limit_len and raw[cand + mlen] == raw[pos + mlen]:
                    mlen += 1
                # Validate opcode encodability:
                # 2-byte: len 3..10, dist 1..1024
                # 3-byte: len 4..67, dist 1..16384
                # 4-byte: len 5..1028, dist 1..131072
                usable = False
                if mlen >= 5:
                    usable = True
                elif mlen == 4 and dist <= 16384:
                    usable = True
                elif mlen == 3 and dist <= 1024:
                    usable = True
                if usable and mlen > best_len:
                    best_len = mlen
                    best_dist = dist
                    if best_len >= 64:
                        break
            cand = prev[cand]
            steps += 1

        if best_len >= 3:
            lit_len = pos - lit_start
            if lit_len >= 4:
                rem = lit_len & 3
                emit_literals(lit_start, lit_len - rem)
                lit_start = pos - rem
                lit_len = rem

            d = best_dist - 1
            if best_len <= 10 and best_dist <= 1024:
                # 2-byte command
                b0 = ((d >> 8) << 5) | ((best_len - 3) << 2) | lit_len
                b1 = d & 0xFF
                out.append(b0)
                out.append(b1)
            elif best_len <= 67 and best_dist <= 16384:
                # 3-byte command
                b0 = 0x80 | (best_len - 4)
                b1 = (lit_len << 6) | ((d >> 8) & 0x3F)
                b2 = d & 0xFF
                out.append(b0)
                out.append(b1)
                out.append(b2)
            else:
                # 4-byte command (len 5..1028, dist 1..131072)
                cl = best_len - 5
                b0 = 0xC0 | ((d >> 16) << 4) | ((cl >> 8) << 2) | lit_len
                b1 = (d >> 8) & 0xFF
                b2 = d & 0xFF
                b3 = cl & 0xFF
                out.append(b0)
                out.append(b1)
                out.append(b2)
                out.append(b3)

            if lit_len:
                out.extend(raw[lit_start:pos])

            # Insert skipped positions into hash table (up to a cap for speed)
            end_match = pos + best_len
            ins_limit = min(end_match, n - 2)
            step_pos = pos + 1
            if best_len <= 64:
                while step_pos < ins_limit:
                    hh = ((raw[step_pos] << 10) ^ (raw[step_pos + 1] << 5) ^ raw[step_pos + 2]) & ht_mask
                    prev[step_pos] = head[hh]
                    head[hh] = step_pos
                    step_pos += 1
            pos = end_match
            lit_start = pos
        else:
            pos += 1

    # Flush remaining literals
    rem_len = n - lit_start
    if rem_len >= 4:
        tail = rem_len & 3
        emit_literals(lit_start, rem_len - tail)
        lit_start = n - tail
        rem_len = tail
    out.append(0xFC | rem_len)
    if rem_len:
        out.extend(raw[lit_start:n])
    return bytes(out)


@dataclass
class Chunk:
    cid: int
    version: int
    data: bytes


@dataclass
class CkMpFile:
    strings: list[tuple[str, int]]  # exact original order: (name, sid)
    id_to_str: dict[int, str]
    str_to_id: dict[str, int]
    chunks: list[Chunk]

    @classmethod
    def from_bytes(cls, raw: bytes) -> "CkMpFile":
        if raw[:4] != b"CkMp":
            raise ValueError(f"Expected CkMp magic, got {raw[:4]!r}")
        num_strings = struct.unpack_from("<I", raw, 4)[0]
        pos = 8
        strings: list[tuple[str, int]] = []
        id_to_str: dict[int, str] = {}
        str_to_id: dict[str, int] = {}
        for _ in range(num_strings):
            slen = raw[pos]
            pos += 1
            s = raw[pos : pos + slen].decode("latin1")
            pos += slen
            sid = struct.unpack_from("<I", raw, pos)[0]
            pos += 4
            strings.append((s, sid))
            id_to_str[sid] = s
            str_to_id[s] = sid

        chunks: list[Chunk] = []
        while pos + 10 <= len(raw):
            cid, ver, csize = struct.unpack_from("<IHI", raw, pos)
            pos += 10
            chunks.append(Chunk(cid=cid, version=ver, data=raw[pos : pos + csize]))
            pos += csize
        if pos != len(raw):
            raise ValueError(f"Trailing bytes after CkMp chunks: {len(raw) - pos}")
        return cls(strings=strings, id_to_str=id_to_str, str_to_id=str_to_id, chunks=chunks)

    def to_bytes(self) -> bytes:
        out = bytearray()
        out.extend(b"CkMp")
        out.extend(struct.pack("<I", len(self.strings)))
        for s, sid in self.strings:
            sb = s.encode("latin1")
            out.append(len(sb))
            out.extend(sb)
            out.extend(struct.pack("<I", sid))
        for ch in self.chunks:
            out.extend(struct.pack("<IHI", ch.cid, ch.version, len(ch.data)))
            out.extend(ch.data)
        return bytes(out)

    def get_chunk(self, name: str) -> Chunk:
        target_cid = self.str_to_id[name]
        for ch in self.chunks:
            if ch.cid == target_cid:
                return ch
        raise KeyError(f"Chunk {name!r} not found")


def parse_subchunks(buf: bytes, start: int = 0, end: int | None = None) -> list[Chunk]:
    if end is None:
        end = len(buf)
    pos = start
    res: list[Chunk] = []
    while pos + 10 <= end:
        cid, ver, csize = struct.unpack_from("<IHI", buf, pos)
        pos += 10
        res.append(Chunk(cid=cid, version=ver, data=buf[pos : pos + csize]))
        pos += csize
    if pos != end:
        raise ValueError(f"Subchunk parse ended at {pos}, expected {end}")
    return res


def serialize_subchunks(chunks: list[Chunk]) -> bytes:
    out = bytearray()
    for ch in chunks:
        out.extend(struct.pack("<IHI", ch.cid, ch.version, len(ch.data)))
        out.extend(ch.data)
    return bytes(out)


def read_u16_bytes(buf: bytes, pos: int) -> tuple[bytes, int]:
    slen = struct.unpack_from("<H", buf, pos)[0]
    pos += 2
    return buf[pos : pos + slen], pos + slen


def find_script_subchunks_offset(buf: bytes, valid_cids: set[int], start: int) -> int | None:
    """Locate the byte offset where subchunks begin inside a Script or ScriptGroup."""
    scan = start
    n = len(buf)
    while scan + 10 <= n:
        cid, _ver, csize = struct.unpack_from("<IHI", buf, scan)
        if cid in valid_cids and scan + 10 + csize <= n:
            # Verify the entire remainder parses cleanly as subchunks
            try:
                parse_subchunks(buf, scan, n)
                return scan
            except ValueError:
                pass
        scan += 1
    return None


def decode_map_str(raw: bytes) -> str:
    try:
        return raw.decode("utf-8")
    except UnicodeDecodeError:
        try:
            return raw.decode("gbk")
        except UnicodeDecodeError:
            return raw.decode("latin1")


if __name__ == "__main__":
    import sys, time

    src = pathlib.Path(sys.argv[1])
    t0 = time.time()
    comp_in = src.read_bytes()
    raw = refpack_decompress(comp_in)
    t1 = time.time()
    ck = CkMpFile.from_bytes(raw)
    rebuilt = ck.to_bytes()
    assert rebuilt == raw, "CkMp round-trip mismatch!"
    t2 = time.time()
    recomp = refpack_compress(rebuilt)
    t3 = time.time()
    redecomp = refpack_decompress(recomp)
    assert redecomp == raw, "RefPack compress/decompress round-trip mismatch!"
    t4 = time.time()
    print(
        f"PASS lossless round-trip! "
        f"orig_comp={len(comp_in)}, raw={len(raw)}, new_comp={len(recomp)} "
        f"(decomp={t1-t0:.2f}s, ckmp={t2-t1:.2f}s, comp={t3-t2:.2f}s, verify={t4-t3:.2f}s)"
    )
