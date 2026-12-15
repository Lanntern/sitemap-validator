"""Build bounded binary patches for signed Windows update payloads."""
from collections import defaultdict
import hashlib
from pathlib import Path
import struct
import zipfile
import zlib

LIMIT = 64 * 1024 * 1024
BLOCK = 1024
ADLER_MOD = 65521


def delta(source, target):
    """Emit copy-from-base and literal instructions, then compress the stream."""
    blocks = defaultdict(list)
    for offset in range(0, len(source) - BLOCK + 1, BLOCK):
        key = zlib.adler32(source[offset:offset + BLOCK])
        if len(blocks[key]) < 8:
            blocks[key].append(offset)
    steps = bytearray()
    position = literal = reused = 0

    def flush(end):
        if end > literal:
            steps.extend(struct.pack("<BI", 0, end - literal))
            steps.extend(target[literal:end])

    latest_start = len(target) - BLOCK
    while position <= latest_start:
        checksum = zlib.adler32(target[position:position + BLOCK])
        while True:
            offsets = blocks.get(checksum, ())
            match = next((base for base in offsets
                          if target[position:position + BLOCK] == source[base:base + BLOCK]), None)
            if match is not None:
                flush(position)
                count = BLOCK
                while (match + count + BLOCK <= len(source) and position + count + BLOCK <= len(target)
                       and source[match + count:match + count + BLOCK] == target[position + count:position + count + BLOCK]):
                    count += BLOCK
                steps.extend(struct.pack("<BII", 1, match, count))
                reused += count
                position += count
                literal = position
                break
            if position == latest_start:
                position += 1
                break
            outgoing, incoming = target[position], target[position + BLOCK]
            a = ((checksum & 0xFFFF) - outgoing + incoming) % ADLER_MOD
            b = ((checksum >> 16) - BLOCK * outgoing + a - 1) % ADLER_MOD
            checksum = (b << 16) | a
            position += 1
    flush(len(target))
    if not reused or len(steps) > LIMIT:
        return None
    return b"SAD1" + struct.pack("<II", len(target), len(steps)) + zlib.compress(steps, 6)


def make_patches(names, build, output, previous):
    targets = [(Path(build) / name).read_bytes() for name in names]
    seen = set()
    for previous_zip in previous:
        with zipfile.ZipFile(previous_zip) as archive:
            for index, (name, target) in enumerate(zip(names, targets)):
                if name not in archive.namelist() or archive.getinfo(name).file_size > LIMIT:
                    continue
                source = archive.read(name)
                if source == target or min(len(source), len(target)) < BLOCK:
                    continue
                key = (index, hashlib.sha256(source).hexdigest())
                if key in seen:
                    continue
                seen.add(key)
                patch = delta(source, target)
                if patch and len(patch) < len(target):
                    (Path(output) / f"win-delta-{index}-{key[1]}.patch").write_bytes(patch)
