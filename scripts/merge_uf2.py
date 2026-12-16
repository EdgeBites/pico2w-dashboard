#!/usr/bin/env python3
"""Merge the pre-formatted FAT filesystem image into UF2 artifact(s).

Modes:
  full  firmware blocks + filesystem blocks  -> dash2_full.uf2
  fs    filesystem blocks only               -> dash2_fs.uf2

The FS region base address is read from the built ELF symbols
(_FS_start/_FS_end) using the toolchain's arm-none-eabi-nm.
"""
import argparse
import glob
import os
import struct
import subprocess
import sys

UF2_MAGIC0 = 0x0A324655  # "UF2\n"
UF2_MAGIC1 = 0x9E5D5157
UF2_FLAG_FAMILY = 0x00002000
RP2040_FAMILY = 0xE48BFF56


def find_nm():
    if args.nm:
        return args.nm
    pats = sorted(
        glob.glob(os.path.expanduser(
            "~/.arduino15/packages/rp2040/tools/pqt-gcc/*/bin/arm-none-eabi-nm")),
        reverse=True)
    if not pats:
        sys.exit("error: arm-none-eabi-nm not found (use --nm)")
    return pats[0]


def elf_fs_range(elf, nm):
    out = subprocess.check_output([nm, elf], text=True)
    start = end = None
    for line in out.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[2] in ("_FS_start", "_FS_end"):
            v = int(parts[0], 16)
            if parts[2] == "_FS_start":
                start = v
            else:
                end = v
    if start is None or end is None or end <= start:
        sys.exit("error: _FS_start/_FS_end not found or invalid in %s" % elf)
    return start, end


def parse_uf2(data):
    """Returns (blocks, flags, family, tail4) - tail = last 4 bytes verbatim"""
    if len(data) % 512 != 0:
        sys.exit("error: UF2 size not multiple of 512")
    blocks, flags, family, tail = [], None, RP2040_FAMILY, None
    for off in range(0, len(data), 512):
        rec = data[off:off + 512]
        m0, m1, f, addr, sz, seq, total, fam = struct.unpack("<8I", rec[:32])
        if m0 != UF2_MAGIC0 or m1 != UF2_MAGIC1:
            continue  # skip padding records if any
        flags, family = f, fam
        tail = rec[508:512]
        blocks.append((addr, rec[32:32 + sz]))
    if not blocks:
        sys.exit("error: no UF2 blocks found in input")
    return blocks, flags, family, tail


def build_uf2(pairs, first_seq, flags, family, tail4):
    total = len(pairs)
    out = bytearray()
    for i, (addr, payload) in enumerate(pairs):
        hdr = struct.pack("<8I", UF2_MAGIC0, UF2_MAGIC1,
                          flags | UF2_FLAG_FAMILY, addr, len(payload),
                          first_seq + i, total, family)
        blk = bytearray(512)
        blk[:32] = hdr
        blk[32:32 + len(payload)] = payload
        blk[508:512] = tail4          # exact-length slice assign
        out += blk
    return bytes(out)


def main():
    global args
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=["full", "fs"])
    ap.add_argument("--in", dest="infile", required=True, help="firmware UF2")
    ap.add_argument("--fat", required=True, help="filesystem image (raw)")
    ap.add_argument("--elf", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--nm", default=None)
    args = ap.parse_args()

    nm = find_nm()
    fs_start, fs_end = elf_fs_range(args.elf, nm)
    fat = open(args.fat, "rb").read()
    if len(fat) != fs_end - fs_start:
        sys.exit("error: fat image is %d bytes but FS region is %d "
                 "(%s..%s)" % (len(fat), fs_end - fs_start,
                               hex(fs_start), hex(fs_end)))

    fw_blocks, flags, family, tail4 = parse_uf2(open(args.infile, "rb").read())
    # one UF2 block carries 256 payload bytes
    fs_bytes_per_block = 256
    fs_pairs = []
    for i in range(0, len(fat), fs_bytes_per_block):
        fs_pairs.append((fs_start + i, fat[i:i + fs_bytes_per_block]))

    if args.mode == "fs":
        data = build_uf2(fs_pairs, 0, flags, family, tail4)
        print("merge_fs: %d fs blocks @%s -> %s (%d bytes)"
              % (len(fs_pairs), hex(fs_start), args.out, len(data)))
    else:
        # concat: preserve original firmware UF2 verbatim (its total/seq intact)
        # and append FS blocks as a separate UF2 section (its own total/seq).
        # This keeps FULL_UF2 as a simple cat for drag-drop, but note that
        # RP2040 BOOTSEL mass-storage may ignore the second section when
        # flashed as a single file. Therefore `make upload-full` now does a
        # two-stage flash (fw then fs) for reliability; FULL_UF2 remains as
        # an artifact for manual copy.
        fw_data = open(args.infile, "rb").read()
        fs_data = build_uf2(fs_pairs, 0, flags, family, tail4)
        data = fw_data + fs_data
        print("merge_full concat: %d fw blocks + %d fs blocks @%s -> %s (%d bytes)"
              % (len(fw_blocks), len(fs_pairs), hex(fs_start),
                 args.out, len(data)))

    open(args.out, "wb").write(data)


if __name__ == "__main__":
    main()
