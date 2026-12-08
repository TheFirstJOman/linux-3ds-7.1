#!/usr/bin/env python3
"""Build the 3DS-Linux AR6014 firmware container from a GodMode9 NWM .app dump.

Usage:
    python3 extract_wifi.py /path/to/wifi_fw.app

The input must be the decrypted NWM NCCH/CXI produced by the 3DS-Linux
GodMode9 script.  The output is fw-ar6014.bin, in the AR6014FW container
format consumed by the AR6014 ath6kl loader.

This is a reconstruction of the missing 3DS-Linux extraction/packing stage.
It does not include Nintendo firmware; it extracts the user's own dump.
"""

import argparse
import hashlib
import pathlib
import struct
import sys
from typing import Dict, List, Optional, Tuple

NCCH_OFFSET = 0x100
EXHEADER_OFFSET = 0x200
EXEFS_ENTRY_SIZE = 0x10
EXEFS_HEADER_SIZE = 0x200
MEDIA_UNIT = 0x200

MAIN_DST = 0x00524C00
DATABASE_DST = 0x0053FE18
STUB_CODE_DST = 0x00527000
STUB_EXEC_ADDR = 0x00915000
RUNTIME_BASE = 0x00100000
POOL_MAGIC = 0x000003ED

UPLOAD_WRITE = 0
UPLOAD_LZ = 1
UPLOAD_EXEC = 2
CONTAINER_MAGIC = b"AR6014FW"
CONTAINER_VERSION = 1

EXPECTED_SIZES = {
    "stub_data": 0x38,
    "stub_code": 0x316,
    "database": 0x1E8,
}


class ExtractError(Exception):
    pass


def u32(data: bytes, offset: int) -> int:
    if offset < 0 or offset + 4 > len(data):
        raise ExtractError("unexpected end of data while reading a 32-bit value")
    return struct.unpack_from("<I", data, offset)[0]


def pair_from_pool(code: bytes, pool: int, first: int, second: int) -> Optional[Tuple[int, int]]:
    """Resolve a pair of runtime addresses into a bounded .code file range."""
    a = u32(code, pool + first)
    b = u32(code, pool + second)
    lo, hi = min(a, b), max(a, b)
    start = lo - RUNTIME_BASE
    end = hi - RUNTIME_BASE
    if lo < RUNTIME_BASE or end <= start or end > len(code):
        return None
    return start, end


def add_range(blocks: Dict[str, Tuple[int, int]], code: bytes, pool: int,
              name: str, first: int, second: int) -> None:
    value = pair_from_pool(code, pool, first, second)
    if value is not None:
        blocks[name] = value


def parse_nwm_pool(code: bytes, pool: int) -> Optional[Dict[str, Tuple[int, int]]]:
    """Recognize the NWM literal-pool layouts seen in 3DS system app builds."""
    blocks: Dict[str, Tuple[int, int]] = {}

    # Later NWM layout: magic is immediately after MAIN_DST.
    if u32(code, pool + 4) == POOL_MAGIC:
        add_range(blocks, code, pool, "main_type1", 0x08, 0x0C)
        add_range(blocks, code, pool, "main_type4", 0x10, 0x14)
        add_range(blocks, code, pool, "main_type5", 0x18, 0x1C)
        if u32(code, pool + 0x28) == DATABASE_DST:
            add_range(blocks, code, pool, "database", 0x20, 0x24)
        if u32(code, pool + 0x34) == STUB_CODE_DST:
            add_range(blocks, code, pool, "stub_code", 0x2C, 0x30)
            add_range(blocks, code, pool, "stub_data", 0x38, 0x3C)
        return blocks

    # 0417builder-style layout. It carries the same six blocks but has an
    # expanded literal pool: the 0x3ED verifier appears at +0x48.
    if (u32(code, pool + 0x0C) == DATABASE_DST and
            u32(code, pool + 0x18) == STUB_CODE_DST and
            u32(code, pool + 0x48) == POOL_MAGIC):
        add_range(blocks, code, pool, "main_type5", 0x04, 0x08)
        add_range(blocks, code, pool, "database", 0x10, 0x14)
        add_range(blocks, code, pool, "stub_code", 0x1C, 0x20)
        add_range(blocks, code, pool, "stub_data", 0x24, 0x28)
        add_range(blocks, code, pool, "main_type1", 0x38, 0x3C)
        add_range(blocks, code, pool, "main_type4", 0x40, 0x44)
        return blocks

    # Older NWM layout, retained for dumps whose pool uses the original
    # compact form. It is useful only if the small stub/database blocks exist.
    if u32(code, pool + 0x1C) == POOL_MAGIC:
        add_range(blocks, code, pool, "main_type5", 0x04, 0x08)
        if u32(code, pool + 0x0C) == DATABASE_DST:
            add_range(blocks, code, pool, "database", 0x10, 0x14)
            if u32(code, pool + 0x18) == STUB_CODE_DST:
                add_range(blocks, code, pool, "stub_code", 0x1C, 0x20)
                add_range(blocks, code, pool, "stub_data", 0x24, 0x28)
            add_range(blocks, code, pool, "main_type1", 0x38, 0x3C)
            add_range(blocks, code, pool, "main_type4", 0x40, 0x44)
        else:
            add_range(blocks, code, pool, "main_type1", 0x0C, 0x10)
            add_range(blocks, code, pool, "main_type4", 0x14, 0x18)
        return blocks

    return None


def find_nwm_blocks(code: bytes) -> Tuple[int, Dict[str, Tuple[int, int]]]:
    candidates: List[Tuple[int, int, Dict[str, Tuple[int, int]]]] = []
    marker = struct.pack("<I", MAIN_DST)

    # The literal pools are word-aligned in .code. Restricting the scan to
    # aligned positions avoids treating incidental data bytes as a pool.
    for pool in range(0, len(code) - 0x4C, 4):
        if code[pool:pool + 4] != marker:
            continue
        blocks = parse_nwm_pool(code, pool)
        if not blocks:
            continue
        # This kernel branch requests database.bin separately at probe time.
        # Reject partial NWM matches rather than producing an incomplete install.
        if not all(name in blocks for name in ("stub_data", "stub_code", "main_type1", "database")):
            continue
        if (blocks["stub_data"][1] - blocks["stub_data"][0]) != EXPECTED_SIZES["stub_data"]:
            continue
        if (blocks["stub_code"][1] - blocks["stub_code"][0]) != EXPECTED_SIZES["stub_code"]:
            continue
        if (blocks["database"][1] - blocks["database"][0]) != EXPECTED_SIZES["database"]:
            continue
        # Prefer the complete pool with a valid database pointer and all
        # six regions; later/expanded pools outrank partial code references.
        score = len(blocks) * 100
        if "database" in blocks:
            score += 50
        if "main_type4" in blocks:
            score += 10
        if "main_type5" in blocks:
            score += 5
        candidates.append((score, pool, blocks))

    if not candidates:
        raise ExtractError(
            "could not locate a complete NWM firmware pool in the decompressed .code; "
            "this app may use an unsupported NWM layout or may not be a decrypted GM9 dump"
        )

    candidates.sort(key=lambda item: (item[0], item[1]), reverse=True)
    _, pool, blocks = candidates[0]
    return pool, blocks


def blz_decompress(data: bytes) -> bytes:
    """Decompress the reverse-LZ .code format used by 3DS NCCH ExeFS."""
    if len(data) < 8:
        return data

    # Some builds append a small amount of data after the compression trailer.
    trailer = None
    appended_len = 0
    for extra_tail in range(0, 0x20, 4):
        pos = len(data) - extra_tail - 8
        if pos < 0:
            break
        packed_length, extra_size = struct.unpack_from("<II", data, pos)
        header_len = packed_length >> 24
        compressed_len = packed_length & 0x00FFFFFF
        if header_len < 8 or compressed_len > len(data) - extra_tail:
            continue
        pad_start = len(data) - extra_tail - header_len
        pad_end = len(data) - extra_tail - 8
        if any(value != 0xFF for value in data[pad_start:pad_end]):
            continue
        trailer = (pos, header_len, compressed_len, extra_size)
        appended_len = extra_tail
        break

    if trailer is None:
        return data

    if appended_len:
        appended = data[-appended_len:]
        data = data[:-appended_len]
    else:
        appended = b""

    pos, header_len, compressed_len, extra_size = trailer
    if data[-4:] == b"\x00\x00\x00\x00" or extra_size == 0:
        return data + appended
    if compressed_len >= len(data):
        compressed_len = len(data)

    prefix_len = len(data) - compressed_len
    compressed = data[prefix_len:len(data) - header_len]
    output_len = len(data) + extra_size - prefix_len
    if output_len <= 0 or output_len > 16 * 1024 * 1024:
        raise ExtractError("invalid BLZ decompressed size")

    output = bytearray(output_len)
    written = 0
    read = 0
    mask = 1
    flags = 0

    while written < output_len:
        if mask == 1:
            if read >= len(compressed):
                raise ExtractError("truncated BLZ stream while reading flags")
            flags = compressed[-1 - read]
            read += 1
            mask = 0x80
        else:
            mask >>= 1

        if flags & mask:
            if read + 1 >= len(compressed):
                raise ExtractError("truncated BLZ back-reference")
            first = compressed[-1 - read]
            second = compressed[-2 - read]
            read += 2
            count = (first >> 4) + 3
            distance = (((first & 0x0F) << 8) | second) + 3
            if distance > written:
                # A small number of 3DS BLZ streams use the two-byte
                # initial-window convention documented by existing decoders.
                if written < 2:
                    raise ExtractError("BLZ back-reference precedes the output window")
                distance = 2
            if written + count > output_len:
                raise ExtractError("BLZ back-reference exceeds decompressed size")
            source = written - distance
            for _ in range(count):
                output[output_len - 1 - written] = output[output_len - 1 - source]
                written += 1
                source += 1
        else:
            if read >= len(compressed):
                raise ExtractError("truncated BLZ literal")
            output[output_len - 1 - written] = compressed[-1 - read]
            read += 1
            written += 1

    return data[:prefix_len] + bytes(output) + appended


def extract_code_from_app(app: bytes) -> bytes:
    if len(app) < 0x200 or app[NCCH_OFFSET:NCCH_OFFSET + 4] != b"NCCH":
        raise ExtractError("input is not a Nintendo 3DS NCCH/CXI .app file")

    exheader_size = u32(app, 0x180)
    exefs_offset = u32(app, 0x1A0) * MEDIA_UNIT
    exefs_size = u32(app, 0x1A4) * MEDIA_UNIT
    if exheader_size < 0x10 or EXHEADER_OFFSET + exheader_size > len(app):
        raise ExtractError("invalid or missing NCCH extended header")
    if exefs_size < EXEFS_HEADER_SIZE or exefs_offset + exefs_size > len(app):
        raise ExtractError("invalid or missing NCCH ExeFS section")

    exefs_header = app[exefs_offset:exefs_offset + EXEFS_HEADER_SIZE]
    code_entry = None
    for index in range(10):
        entry = exefs_header[index * EXEFS_ENTRY_SIZE:(index + 1) * EXEFS_ENTRY_SIZE]
        name = entry[:8].split(b"\x00", 1)[0]
        if name == b".code":
            section_offset, section_size = struct.unpack_from("<II", entry, 8)
            code_entry = (section_offset, section_size)
            break
    if code_entry is None:
        raise ExtractError("the NWM app does not contain an ExeFS .code section")

    section_offset, section_size = code_entry
    code_start = exefs_offset + EXEFS_HEADER_SIZE + section_offset
    code_end = code_start + section_size
    if code_start < exefs_offset + EXEFS_HEADER_SIZE or code_end > exefs_offset + exefs_size:
        raise ExtractError("ExeFS .code range exceeds the declared ExeFS section")

    code = app[code_start:code_end]
    compressed = bool(app[EXHEADER_OFFSET + 0x0D] & 0x01)
    if compressed:
        code = blz_decompress(code)
    if len(code) < 0x1000:
        raise ExtractError("extracted NWM .code is unexpectedly small")
    return code


def build_container(blocks: Dict[str, Tuple[int, int]], code: bytes) -> bytes:
    """Build the 4-step upload sequence expected by the AR6014 ath6kl port."""
    def part(name: str) -> bytes:
        start, end = blocks[name]
        return code[start:end]

    stub_data = part("stub_data")
    stub_code = part("stub_code")
    main_type1 = part("main_type1")
    if len(stub_data) != EXPECTED_SIZES["stub_data"]:
        raise ExtractError("stub_data has an unexpected size")
    if len(stub_code) != EXPECTED_SIZES["stub_code"]:
        raise ExtractError("stub_code has an unexpected size")
    if not main_type1:
        raise ExtractError("main_type1 is empty")

    # The AR6014FW loader replays each descriptor in order:
    #  1. place stub data at 0x524C00
    #  2. place stub code at 0x527000
    #  3. execute the stub at 0x915000
    #  4. stream Main.type1 to 0x524C00 using BMI fast-download
    parts = [
        (UPLOAD_WRITE, MAIN_DST, stub_data),
        (UPLOAD_WRITE, STUB_CODE_DST, stub_code),
        (UPLOAD_EXEC, STUB_EXEC_ADDR, b""),
        (UPLOAD_LZ, MAIN_DST, main_type1),
    ]

    header = CONTAINER_MAGIC + struct.pack("<II", CONTAINER_VERSION, len(parts))
    descriptors = b"".join(
        struct.pack("<III", method, address, len(payload))
        for method, address, payload in parts
    )
    payload = b"".join(payload for _, _, payload in parts)
    return header + descriptors + payload


def extract(app_path: pathlib.Path, output_path: pathlib.Path,
            dump_dir: Optional[pathlib.Path] = None) -> None:
    app = app_path.read_bytes()
    code = extract_code_from_app(app)
    pool, blocks = find_nwm_blocks(code)
    if "database" not in blocks:
        raise ExtractError("the NWM image does not contain the required 488-byte database.bin dataset")
    database_start, database_end = blocks["database"]
    if database_end - database_start != EXPECTED_SIZES["database"]:
        raise ExtractError("database.bin must be exactly 488 bytes")
    firmware = build_container(blocks, code)
    output_path.write_bytes(firmware)

    if dump_dir is not None:
        dump_dir.mkdir(parents=True, exist_ok=True)
        for name, (start, end) in blocks.items():
            (dump_dir / (name + ".bin")).write_bytes(code[start:end])

    print("NWM .code: {} bytes".format(len(code)))
    print("Firmware pool: 0x{:X}".format(pool))
    for name in ("stub_data", "stub_code", "main_type1", "main_type4", "database", "main_type5"):
        if name in blocks:
            start, end = blocks[name]
            print("  {:12s} {:6d} bytes".format(name, end - start))
    print("Wrote: {} ({} bytes)".format(output_path, len(firmware)))
    print("SHA-256: {}".format(hashlib.sha256(firmware).hexdigest()))


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", nargs="?", help="decrypted wifi_fw.app from GodMode9")
    parser.add_argument("-o", "--output", help="output path (default: fw-ar6014.bin beside the app)")
    parser.add_argument("--dump-components", metavar="DIR",
                        help="also write the extracted NWM blocks to this directory")
    args = parser.parse_args()

    app_value = args.app
    if not app_value:
        app_value = input("Path to wifi_fw.app: ").strip().strip('"')
    if not app_value:
        print("No input file was supplied.", file=sys.stderr)
        return 2

    app_path = pathlib.Path(app_value).expanduser()
    if not app_path.is_file():
        print("Input file not found: {}".format(app_path), file=sys.stderr)
        return 2

    output_path = pathlib.Path(args.output).expanduser() if args.output else app_path.with_name("fw-ar6014.bin")
    dump_dir = pathlib.Path(args.dump_components).expanduser() if args.dump_components else None

    try:
        extract(app_path, output_path, dump_dir)
    except (OSError, ExtractError, struct.error) as exc:
        print("Extraction failed: {}".format(exc), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
