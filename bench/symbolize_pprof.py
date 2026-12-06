#!/usr/bin/env python3
"""Symbolize a pprof protobuf (.pb) in place using addr2line (-i inlines) and nm (-D fallback).

go tool pprof's built-in DWARF reader scans .debug_info linearly per address and omits C++
inlined frames and linkage names. Pre-symbolizing the profile right after capture makes
go tool pprof queries instant (~50 ms), preserves full C++ demangled names, inlined call
frames, and file:line info, and keeps saved .pb files valid for -diff_base across rebuilds.
"""

from __future__ import annotations

import bisect
import gzip
import os
import struct
import subprocess
import sys
import tempfile


def read_varint(buf: memoryview, pos: int) -> tuple[int, int]:
    result = 0
    shift = 0
    while pos < len(buf):
        b = buf[pos]
        pos += 1
        result |= (b & 0x7F) << shift
        if (b & 0x80) == 0:
            return result, pos
        shift += 7
    raise ValueError("truncated varint")


def encode_varint(v: int) -> bytes:
    if v < 0:
        v &= (1 << 64) - 1
    out = bytearray()
    while v >= 0x80:
        out.append((v & 0x7F) | 0x80)
        v >>= 7
    out.append(v)
    return bytes(out)


def encode_tag(field: int, wire: int) -> bytes:
    return encode_varint((field << 3) | wire)


def encode_uint64(field: int, v: int) -> bytes:
    if v == 0:
        return b""
    return encode_tag(field, 0) + encode_varint(v)


def encode_int64(field: int, v: int) -> bytes:
    if v == 0:
        return b""
    return encode_tag(field, 0) + encode_varint(v)


def encode_bool(field: int, v: bool) -> bytes:
    if not v:
        return b""
    return encode_tag(field, 0) + b"\x01"


def encode_bytes(field: int, data: bytes) -> bytes:
    return encode_tag(field, 2) + encode_varint(len(data)) + data


def iter_fields(data: bytes | memoryview):
    mv = memoryview(data)
    pos = 0
    n = len(mv)
    while pos < n:
        start = pos
        tag, pos = read_varint(mv, pos)
        field = tag >> 3
        wire = tag & 7
        if wire == 0:
            val, pos = read_varint(mv, pos)
            yield field, wire, val, bytes(mv[start:pos])
        elif wire == 1:
            end = pos + 8
            yield field, wire, bytes(mv[pos:end]), bytes(mv[start:end])
            pos = end
        elif wire == 2:
            length, pos = read_varint(mv, pos)
            end = pos + length
            yield field, wire, bytes(mv[pos:end]), bytes(mv[start:end])
            pos = end
        elif wire == 5:
            end = pos + 4
            yield field, wire, bytes(mv[pos:end]), bytes(mv[start:end])
            pos = end
        else:
            raise ValueError(f"unsupported wire type {wire}")


def parse_elf_load_segments(path: str) -> tuple[int, list[tuple[int, int, int, int]]]:
    """Return (e_type, list of (p_flags, p_offset, p_vaddr, p_filesz)) for PT_LOAD segments."""
    try:
        with open(path, "rb") as f:
            ehdr = f.read(64)
            if len(ehdr) < 64 or ehdr[:4] != b"\x7fELF" or ehdr[4] != 2 or ehdr[5] != 1:
                return 0, []
            e_type = struct.unpack_from("<H", ehdr, 16)[0]
            e_phoff = struct.unpack_from("<Q", ehdr, 32)[0]
            e_phentsize = struct.unpack_from("<H", ehdr, 54)[0]
            e_phnum = struct.unpack_from("<H", ehdr, 56)[0]
            if e_phentsize < 56 or e_phnum == 0:
                return e_type, []
            f.seek(e_phoff)
            phdrs = f.read(e_phentsize * e_phnum)
            segs = []
            for i in range(e_phnum):
                off = i * e_phentsize
                p_type = struct.unpack_from("<I", phdrs, off)[0]
                if p_type == 1:  # PT_LOAD
                    p_flags = struct.unpack_from("<I", phdrs, off + 4)[0]
                    p_offset = struct.unpack_from("<Q", phdrs, off + 8)[0]
                    p_vaddr = struct.unpack_from("<Q", phdrs, off + 16)[0]
                    p_filesz = struct.unpack_from("<Q", phdrs, off + 32)[0]
                    segs.append((p_flags, p_offset, p_vaddr, p_filesz))
            return e_type, segs
    except OSError:
        return 0, []


def runtime_to_elf_vaddr(
    addr: int,
    m_start: int,
    m_offset: int,
    e_type: int,
    segs: list[tuple[int, int, int, int]],
    page_size: int = 4096,
) -> int:
    if e_type == 2:  # ET_EXEC (non-PIE)
        return addr
    page_mask = ~(page_size - 1)
    file_off = (addr - m_start) + m_offset
    # Prefer executable PT_LOAD segments (PF_X = 1) using page-rounded mapping boundaries,
    # since /proc/self/maps records only r-xp mappings and a segment may begin mid-page.
    for require_exec in (True, False):
        for p_flags, p_offset, p_vaddr, p_filesz in segs:
            if require_exec and (p_flags & 1) == 0:
                continue
            seg_page_start = p_offset & page_mask
            seg_page_end = (p_offset + max(p_filesz, 1) + page_size - 1) & page_mask
            if seg_page_start <= m_offset < seg_page_end and p_offset <= file_off < p_offset + max(p_filesz, 1):
                return file_off + (p_vaddr - p_offset)
        for p_flags, p_offset, p_vaddr, p_filesz in segs:
            if require_exec and (p_flags & 1) == 0:
                continue
            seg_page_start = p_offset & page_mask
            seg_page_end = (p_offset + max(p_filesz, 1) + page_size - 1) & page_mask
            if seg_page_start <= m_offset < seg_page_end:
                return file_off + (p_vaddr - p_offset)
    return file_off


def load_nm_symbols(path: str) -> tuple[list[int], list[tuple[int, str]]]:
    """Load sorted text symbols from nm -D (and static .symtab if present) for stripped libs."""
    syms: dict[int, tuple[int, str]] = {}
    for flags in (["nm", "-D", "-S", "--defined-only", "-C", path], ["nm", "-S", "--defined-only", "-C", path]):
        try:
            proc = subprocess.run(flags, capture_output=True, text=True, check=False)
        except OSError:
            continue
        if proc.returncode != 0:
            continue
        for line in proc.stdout.splitlines():
            parts = line.split(None, 3)
            if len(parts) == 4:
                addr_s, size_s, sym_type, name = parts
                if sym_type not in ("T", "t", "W", "w", "i", "I"):
                    continue
                try:
                    addr = int(addr_s, 16)
                    size = int(size_s, 16)
                except ValueError:
                    continue
            elif len(parts) == 3:
                addr_s, sym_type, name = parts
                if sym_type not in ("T", "t", "W", "w", "i", "I"):
                    continue
                try:
                    addr = int(addr_s, 16)
                except ValueError:
                    continue
                size = 0
            else:
                continue
            if addr == 0:
                continue
            if "@@" in name:
                name = name.split("@@", 1)[0]
            elif "@" in name:
                name = name.split("@", 1)[0]
            # Prefer non-empty sized symbols; avoid overwriting if already set with a size.
            if addr not in syms or (syms[addr][0] == 0 and size > 0):
                syms[addr] = (size, name)
    sorted_addrs = sorted(syms.keys())
    sorted_vals = [syms[a] for a in sorted_addrs]
    return sorted_addrs, sorted_vals


def lookup_nm_symbol(vaddr: int, addrs: list[int], vals: list[tuple[int, str]]) -> str | None:
    if not addrs:
        return None
    idx = bisect.bisect_right(addrs, vaddr) - 1
    if idx < 0:
        return None
    sym_addr = addrs[idx]
    sym_size, name = vals[idx]
    if sym_size > 0 and vaddr < sym_addr + sym_size:
        return name
    return None


def run_addr2line(path: str, elf_vaddrs: list[int]) -> dict[int, list[tuple[str, str, int]]]:
    """Batch-resolve ELF vaddrs to [(func_name, filename, line), ...] (innermost first)."""
    if not elf_vaddrs:
        return {}
    stdin_text = "\n".join(f"0x{a:x}" for a in elf_vaddrs) + "\n"
    try:
        proc = subprocess.run(
            ["addr2line", "-a", "-f", "-C", "-i", "-e", path],
            input=stdin_text,
            capture_output=True,
            text=True,
            check=False,
        )
    except OSError:
        return {}
    if proc.returncode != 0:
        return {}

    lines = proc.stdout.splitlines()
    results: dict[int, list[tuple[str, str, int]]] = {}
    idx = 0
    n = len(lines)
    addr_idx = 0
    while idx < n and addr_idx < len(elf_vaddrs):
        if not lines[idx].startswith("0x"):
            idx += 1
            continue
        req_addr = elf_vaddrs[addr_idx]
        addr_idx += 1
        idx += 1
        frames: list[tuple[str, str, int]] = []
        while idx + 1 < n and not lines[idx].startswith("0x"):
            func = lines[idx].strip()
            loc = lines[idx + 1].strip()
            idx += 2
            # Strip trailing " (discriminator N)" emitted by GNU binutils addr2line.
            disc = loc.find(" (discriminator ")
            if disc != -1:
                loc = loc[:disc]
            filename = ""
            lineno = 0
            if ":" in loc:
                fpart, lpart = loc.rsplit(":", 1)
                if fpart != "??":
                    filename = fpart
                if lpart.isdigit():
                    lineno = int(lpart)
            if func != "??" and filename:
                frames.append((func, filename, lineno))
        if frames:
            results[req_addr] = frames
    return results


def symbolize_profile(pb_path: str) -> None:
    with open(pb_path, "rb") as f:
        raw = f.read()
    is_gzip = raw[:2] == b"\x1f\x8b"
    if is_gzip:
        raw = gzip.decompress(raw)

    other_chunks: list[bytes] = []
    strings: list[str] = []
    mappings: list[dict] = []
    locations: list[dict] = []
    functions: list[dict] = []

    for field, wire, val, chunk in iter_fields(raw):
        if field == 3 and wire == 2:
            m = {"id": 0, "start": 0, "limit": 0, "offset": 0, "filename_idx": 0, "extra": []}
            for mf, mw, mv, mchunk in iter_fields(val):
                if mf == 1 and mw == 0:
                    m["id"] = mv
                elif mf == 2 and mw == 0:
                    m["start"] = mv
                elif mf == 3 and mw == 0:
                    m["limit"] = mv
                elif mf == 4 and mw == 0:
                    m["offset"] = mv
                elif mf == 5 and mw == 0:
                    m["filename_idx"] = mv
                elif mf in (7, 8, 9, 10) and mw == 0:
                    continue
                else:
                    m["extra"].append(mchunk)
            mappings.append(m)
        elif field == 4 and wire == 2:
            loc = {"id": 0, "mapping_id": 0, "address": 0, "lines": [], "extra": []}
            for lf, lw, lv, lchunk in iter_fields(val):
                if lf == 1 and lw == 0:
                    loc["id"] = lv
                elif lf == 2 and lw == 0:
                    loc["mapping_id"] = lv
                elif lf == 3 and lw == 0:
                    loc["address"] = lv
                elif lf == 4 and lw == 2:
                    loc["lines"].append(lchunk)
                else:
                    loc["extra"].append(lchunk)
            locations.append(loc)
        elif field == 5 and wire == 2:
            fn = {"id": 0, "raw": chunk}
            for ff, fw, fv, _ in iter_fields(val):
                if ff == 1 and fw == 0:
                    fn["id"] = fv
            functions.append(fn)
        elif field == 6 and wire == 2:
            strings.append(val.decode("utf-8", errors="replace"))
        else:
            other_chunks.append(chunk)

    if not strings:
        strings.append("")
    str_index = {s: i for i, s in enumerate(strings)}

    def intern(s: str) -> int:
        if not s:
            return 0
        idx = str_index.get(s)
        if idx is None:
            idx = len(strings)
            strings.append(s)
            str_index[s] = idx
        return idx

    next_func_id = max((fn["id"] for fn in functions), default=0) + 1
    func_cache: dict[tuple[str, str], int] = {}
    new_functions: list[tuple[int, int, int]] = []  # (id, name_idx, file_idx)

    def get_func_id(name: str, filename: str) -> int:
        nonlocal next_func_id
        key = (name, filename)
        fid = func_cache.get(key)
        if fid is None:
            fid = next_func_id
            next_func_id += 1
            func_cache[key] = fid
            new_functions.append((fid, intern(name), intern(filename)))
        return fid

    mapping_by_id = {m["id"]: m for m in mappings}
    locs_by_mapping: dict[int, list[dict]] = {}
    for loc in locations:
        if loc["lines"]:
            continue
        mid = loc["mapping_id"]
        if mid != 0 and mid in mapping_by_id:
            locs_by_mapping.setdefault(mid, []).append(loc)

    mapping_flags: dict[int, tuple[bool, bool, bool, bool]] = {}

    for mid, mlocs in locs_by_mapping.items():
        m = mapping_by_id[mid]
        fname_idx = m["filename_idx"]
        fname = strings[fname_idx] if 0 <= fname_idx < len(strings) else ""
        if not fname or not os.path.isfile(fname):
            continue
        e_type, segs = parse_elf_load_segments(fname)
        if e_type == 0:
            continue

        vaddr_by_loc = [
            runtime_to_elf_vaddr(loc["address"], m["start"], m["offset"], e_type, segs) for loc in mlocs
        ]
        unique_vaddrs = sorted(set(vaddr_by_loc))
        resolved = run_addr2line(fname, unique_vaddrs)

        unresolved = [v for v in unique_vaddrs if v not in resolved]
        nm_resolved: dict[int, str] = {}
        if unresolved:
            nm_addrs, nm_vals = load_nm_symbols(fname)
            if nm_addrs:
                for v in unresolved:
                    sym = lookup_nm_symbol(v, nm_addrs, nm_vals)
                    if sym:
                        nm_resolved[v] = sym

        has_fn = False
        has_file = False
        has_line = False
        has_inline = False

        for loc, vaddr in zip(mlocs, vaddr_by_loc):
            frames = resolved.get(vaddr)
            if frames:
                has_fn = True
                if len(frames) > 1:
                    has_inline = True
                for func_name, src_file, lineno in frames:
                    if src_file:
                        has_file = True
                    if lineno > 0:
                        has_line = True
                    fid = get_func_id(func_name, src_file)
                    line_msg = encode_uint64(1, fid) + encode_int64(2, lineno)
                    loc["lines"].append(encode_bytes(4, line_msg))
            elif vaddr in nm_resolved:
                has_fn = True
                fid = get_func_id(nm_resolved[vaddr], fname)
                line_msg = encode_uint64(1, fid)
                loc["lines"].append(encode_bytes(4, line_msg))
            else:
                has_fn = True
                fid = get_func_id(f"[{os.path.basename(fname)} +0x{vaddr:x}]", fname)
                line_msg = encode_uint64(1, fid)
                loc["lines"].append(encode_bytes(4, line_msg))

        if has_fn:
            mapping_flags[mid] = (has_fn, has_file, has_line, has_inline)

    # Re-encode profile.
    out = bytearray()
    for chunk in other_chunks:
        out.extend(chunk)

    for m in mappings:
        mb = bytearray()
        mb.extend(encode_uint64(1, m["id"]))
        mb.extend(encode_uint64(2, m["start"]))
        mb.extend(encode_uint64(3, m["limit"]))
        mb.extend(encode_uint64(4, m["offset"]))
        mb.extend(encode_int64(5, m["filename_idx"]))
        for ex in m["extra"]:
            mb.extend(ex)
        flags = mapping_flags.get(m["id"])
        if flags is not None:
            has_fn, has_file, has_line, has_inline = flags
            mb.extend(encode_bool(7, has_fn))
            mb.extend(encode_bool(8, has_file))
            mb.extend(encode_bool(9, has_line))
            mb.extend(encode_bool(10, has_inline))
        out.extend(encode_bytes(3, bytes(mb)))

    for loc in locations:
        lb = bytearray()
        lb.extend(encode_uint64(1, loc["id"]))
        lb.extend(encode_uint64(2, loc["mapping_id"]))
        lb.extend(encode_uint64(3, loc["address"]))
        for lchunk in loc["lines"]:
            lb.extend(lchunk)
        for ex in loc["extra"]:
            lb.extend(ex)
        out.extend(encode_bytes(4, bytes(lb)))

    for fn in functions:
        out.extend(fn["raw"])

    for fid, name_idx, file_idx in new_functions:
        fb = bytearray()
        fb.extend(encode_uint64(1, fid))
        fb.extend(encode_int64(2, name_idx))
        fb.extend(encode_int64(3, name_idx))
        fb.extend(encode_int64(4, file_idx))
        out.extend(encode_bytes(5, bytes(fb)))

    for s in strings:
        out.extend(encode_bytes(6, s.encode("utf-8")))

    payload = gzip.compress(bytes(out)) if is_gzip else bytes(out)
    out_dir = os.path.dirname(os.path.abspath(pb_path))
    fd, tmp_path = tempfile.mkstemp(prefix=".sym-", suffix=".pb", dir=out_dir)
    try:
        with os.fdopen(fd, "wb") as f:
            f.write(payload)
        os.replace(tmp_path, pb_path)
    except Exception:
        try:
            os.unlink(tmp_path)
        except OSError:
            pass
        raise


def main() -> int:
    if len(sys.argv) != 2:
        print("usage: symbolize_pprof.py <profile.pb>", file=sys.stderr)
        return 2
    symbolize_profile(sys.argv[1])
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
