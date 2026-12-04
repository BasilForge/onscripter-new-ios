#!/usr/bin/env python3
"""Packs a plain ONScripter script into the compressed .file format that a
--release-build engine reads (ScriptHandler::readScript), or unpacks one.

    ons-script-pack.py pack   <plain.txt> <out.file>
    ons-script-pack.py unpack <in.file>   <plain.txt>

The tables are read from Engine/Handlers/Script.cpp, so they cannot drift
from the engine.
"""
import pathlib
import re
import struct
import sys
import zlib

SOURCE = pathlib.Path(__file__).resolve().parent.parent / "Engine" / "Handlers" / "Script.cpp"


def load_format():
    text = SOURCE.read_text(encoding="utf-8")

    def array(name):
        body = re.search(name + r"\[\d*\]\{([^}]*)\}", text).group(1)
        return [int(v, 0) for v in body.split(",") if v.strip()]

    def scalar(name):
        return int(re.search(name + r"\{(\w+)\}", text).group(1), 0)

    table = array("CompressedConversionTable")
    if sorted(table) != list(range(256)):
        sys.exit("CompressedConversionTable is not a permutation")
    return table, array("CompressedCrcA"), array("CompressedCrcB"), scalar("CompressedMagic"), scalar("CompressedVersion")


TABLE, CRC_A, CRC_B, MAGIC, VERSION = load_format()
INVERSE = [0] * 256
for plain, coded in enumerate(TABLE):
    INVERSE[coded] = plain


def decode(data, crc):
    return bytes(TABLE[b ^ crc[0]] ^ crc[1] for b in data)


def encode(data, crc):
    return bytes(INVERSE[b ^ crc[1]] ^ crc[0] for b in data)


def pack(plain):
    compressed = encode(zlib.compress(encode(plain, CRC_B), 9), CRC_A)
    return struct.pack("<4I", MAGIC, len(compressed), len(plain), VERSION) + compressed


def unpack(packed):
    magic, compressed, decompressed, version = struct.unpack_from("<4I", packed)
    if magic != MAGIC or version != VERSION:
        sys.exit("not a compressed script")
    plain = decode(zlib.decompress(decode(packed[16:16 + compressed], CRC_A)), CRC_B)
    if len(plain) != decompressed:
        sys.exit("length mismatch")
    return plain


def main():
    if len(sys.argv) != 4 or sys.argv[1] not in ("pack", "unpack"):
        sys.exit(__doc__)
    data = pathlib.Path(sys.argv[2]).read_bytes()
    result = pack(data) if sys.argv[1] == "pack" else unpack(data)
    if sys.argv[1] == "pack":
        assert unpack(result) == data  # self-check: the round trip must be exact
    pathlib.Path(sys.argv[3]).write_bytes(result)


if __name__ == "__main__":
    main()
