#!/usr/bin/env python3
"""Lossless LZ4 HDTEXPK1 archive packer for Def Jam: Fight for NY Switch HD texture packs.

Format (little-endian):
  Header (32 bytes):
    char[8]  magic        = b"HDTEXPK1"
    uint32   version      = 1
    uint32   count
    uint64   index_offset
    uint64   index_size
  Blobs (starting at offset 32):
    Raw LZ4 block bytes (flags=1) or raw DDS bytes (flags=0) if LZ4 did not shrink.
  Index (at index_offset, index_size bytes):
    count consecutive records:
      uint64 offset
      uint32 comp_size
      uint32 raw_size
      uint16 flags        (1 = LZ4 raw block, 0 = stored raw)
      uint16 path_len
      bytes  path[path_len]  (POSIX relative path inside pack dir)
"""

import argparse
import concurrent.futures
import os
import struct
import sys
import time

try:
    import lz4.block
except ImportError:
    sys.stderr.write("Error: python package 'lz4' is required (pip install lz4)\n")
    sys.exit(1)

MAGIC = b"HDTEXPK1"
VERSION = 1
HDR_FMT = "<8sIIQQ"
HDR_SIZE = struct.calcsize(HDR_FMT)
ENT_FMT = "<QIIHH"
ENT_SIZE = struct.calcsize(ENT_FMT)


def _compress_one(args):
    full_path, rel_path, level = args
    with open(full_path, "rb") as f:
        raw = f.read()
    raw_size = len(raw)
    comp = lz4.block.compress(raw, mode="high_compression", compression=level, store_size=False)
    if len(comp) < raw_size:
        return rel_path, raw_size, 1, comp
    return rel_path, raw_size, 0, raw


def _verify_archive_against_dir(archive_path, pack_dir, check_originals=False):
    with open(archive_path, "rb") as f:
        hdr = f.read(HDR_SIZE)
        if len(hdr) != HDR_SIZE:
            raise ValueError(f"truncated header in {archive_path}")
        magic, ver, count, idx_off, idx_sz = struct.unpack(HDR_FMT, hdr)
        if magic != MAGIC or ver != VERSION:
            raise ValueError(f"bad header magic/version in {archive_path}: {magic!r} v{ver}")
        f.seek(idx_off)
        idx = f.read(idx_sz)
        if len(idx) != idx_sz:
            raise ValueError(f"truncated index in {archive_path}")

        pos = 0
        entries = []
        for _ in range(count):
            if pos + ENT_SIZE > idx_sz:
                raise ValueError("index overflow reading entry header")
            off, comp_sz, raw_sz, flags, path_len = struct.unpack_from(ENT_FMT, idx, pos)
            pos += ENT_SIZE
            if pos + path_len > idx_sz:
                raise ValueError("index overflow reading path")
            rel = idx[pos : pos + path_len].decode("utf-8")
            pos += path_len
            entries.append((rel, off, comp_sz, raw_sz, flags))

        if pos != idx_sz:
            raise ValueError(f"index size mismatch: consumed {pos} != {idx_sz}")

        for rel, off, comp_sz, raw_sz, flags in entries:
            f.seek(off)
            blob = f.read(comp_sz)
            if len(blob) != comp_sz:
                raise ValueError(f"truncated blob for {rel}")
            if flags == 1:
                data = lz4.block.decompress(blob, uncompressed_size=raw_sz)
            elif flags == 0:
                data = blob
            else:
                raise ValueError(f"unknown flags {flags} for {rel}")
            if len(data) != raw_sz:
                raise ValueError(f"size mismatch for {rel}: {len(data)} != {raw_sz}")
            if raw_sz < 128 or data[:4] != b"DDS ":
                raise ValueError(f"invalid DDS header for {rel}")
            if check_originals:
                orig_path = os.path.join(pack_dir, rel.replace("/", os.sep))
                with open(orig_path, "rb") as orig_f:
                    orig = orig_f.read()
                if data != orig:
                    raise ValueError(f"byte-for-byte mismatch for {rel}")

        return count


def _remove_empty_dirs(root):
    removed = 0
    for dirpath, dirnames, filenames in os.walk(root, topdown=False):
        if os.path.abspath(dirpath) == os.path.abspath(root):
            continue
        if not dirnames and not filenames:
            os.rmdir(dirpath)
            removed += 1
    return removed


def cmd_pack(args):
    pack_dir = os.path.abspath(args.pack_dir)
    if not os.path.isdir(pack_dir):
        sys.stderr.write(f"Error: directory not found: {pack_dir}\n")
        return 1

    dds_files = []
    for dirpath, _, filenames in os.walk(pack_dir):
        for fn in filenames:
            if fn.lower().endswith(".dds"):
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, pack_dir).replace(os.sep, "/")
                if len(rel.encode("utf-8")) > 65535:
                    raise ValueError(f"path too long: {rel}")
                dds_files.append((full, rel))
    dds_files.sort(key=lambda x: x[1])

    if not dds_files:
        print(f"[skip] no .dds files found in {pack_dir}")
        return 0

    t0 = time.monotonic()
    tmp_path = os.path.join(pack_dir, "textures.hdpack.tmp")
    final_path = os.path.join(pack_dir, "textures.hdpack")
    raw_total = 0
    comp_total = 0
    stored_raw = 0
    index_parts = []
    workers = args.workers or max(1, min(4, (os.cpu_count() or 2) - 1))

    print(f"[pack] {os.path.basename(pack_dir)}: {len(dds_files)} DDS files, level={args.level}, workers={workers}")
    with open(tmp_path, "wb") as out:
        out.write(b"\x00" * HDR_SIZE)
        cur_off = HDR_SIZE
        tasks = [(full, rel, args.level) for full, rel in dds_files]
        with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
            for rel, raw_sz, flags, blob in ex.map(_compress_one, tasks, chunksize=16):
                out.write(blob)
                rel_b = rel.encode("utf-8")
                index_parts.append(struct.pack(ENT_FMT, cur_off, len(blob), raw_sz, flags, len(rel_b)))
                index_parts.append(rel_b)
                cur_off += len(blob)
                raw_total += raw_sz
                comp_total += len(blob)
                if flags == 0:
                    stored_raw += 1

        index_data = b"".join(index_parts)
        idx_off = cur_off
        idx_sz = len(index_data)
        out.write(index_data)
        out.seek(0)
        out.write(struct.pack(HDR_FMT, MAGIC, VERSION, len(dds_files), idx_off, idx_sz))
        out.flush()
        os.fsync(out.fileno())

    archive_sz = os.path.getsize(tmp_path)
    if archive_sz > 3_500_000_000:
        os.remove(tmp_path)
        raise RuntimeError(f"archive exceeds 3.5 GB FAT32 safety limit ({archive_sz} bytes)")

    t1 = time.monotonic()
    print(f"[verify] checking byte-for-byte integrity of {len(dds_files)} entries...")
    _verify_archive_against_dir(tmp_path, pack_dir, check_originals=True)
    os.replace(tmp_path, final_path)
    t2 = time.monotonic()

    ratio = (100.0 * archive_sz / raw_total) if raw_total else 0.0
    saved_mib = (raw_total - archive_sz) / 1048576.0
    print(
        f"[done] {os.path.basename(pack_dir)}: {raw_total/1048576:.1f} MiB -> {archive_sz/1048576:.1f} MiB "
        f"({ratio:.1f}%, saved {saved_mib:.1f} MiB, raw_stored={stored_raw}, "
        f"pack={t1-t0:.1f}s, verify={t2-t1:.1f}s)"
    )

    if args.remove_originals:
        removed_files = 0
        for full, _ in dds_files:
            os.remove(full)
            removed_files += 1
        removed_dirs = _remove_empty_dirs(pack_dir)
        print(f"[clean] removed {removed_files} original .dds files and {removed_dirs} empty dirs")

    return 0


def cmd_verify(args):
    pack_dir = os.path.abspath(args.pack_dir)
    archive_path = os.path.join(pack_dir, "textures.hdpack")
    if not os.path.isfile(archive_path):
        sys.stderr.write(f"Error: archive not found: {archive_path}\n")
        return 1
    t0 = time.monotonic()
    count = _verify_archive_against_dir(archive_path, pack_dir, check_originals=False)
    print(f"[ok] {archive_path}: verified {count} DDS entries in {time.monotonic()-t0:.1f}s")
    return 0


def cmd_unpack(args):
    pack_dir = os.path.abspath(args.pack_dir)
    archive_path = os.path.join(pack_dir, "textures.hdpack")
    if not os.path.isfile(archive_path):
        sys.stderr.write(f"Error: archive not found: {archive_path}\n")
        return 1
    with open(archive_path, "rb") as f:
        hdr = f.read(HDR_SIZE)
        magic, ver, count, idx_off, idx_sz = struct.unpack(HDR_FMT, hdr)
        if magic != MAGIC or ver != VERSION:
            raise ValueError(f"bad header in {archive_path}")
        f.seek(idx_off)
        idx = f.read(idx_sz)
        pos = 0
        for _ in range(count):
            off, comp_sz, raw_sz, flags, path_len = struct.unpack_from(ENT_FMT, idx, pos)
            pos += ENT_SIZE
            rel = idx[pos : pos + path_len].decode("utf-8")
            pos += path_len
            f.seek(off)
            blob = f.read(comp_sz)
            data = lz4.block.decompress(blob, uncompressed_size=raw_sz) if flags == 1 else blob
            out_path = os.path.join(pack_dir, rel.replace("/", os.sep))
            os.makedirs(os.path.dirname(out_path), exist_ok=True)
            with open(out_path, "wb") as out:
                out.write(data)
    print(f"[unpacked] restored {count} .dds files into {pack_dir}")
    return 0


def main():
    p = argparse.ArgumentParser(description="Pack/verify/unpack HDTEXPK1 LZ4 texture archives")
    sub = p.add_subparsers(dest="cmd", required=True)

    sp = sub.add_parser("pack", help="Pack all .dds files in <pack_dir> into textures.hdpack")
    sp.add_argument("pack_dir")
    sp.add_argument("--level", type=int, default=9, help="LZ4 HC compression level (1-12, default 9)")
    sp.add_argument("--workers", type=int, default=0, help="Worker threads (default: min(4, nproc-1))")
    sp.add_argument("--remove-originals", action="store_true", help="Remove .dds files after byte-for-byte verification")
    sp.set_defaults(func=cmd_pack)

    sv = sub.add_parser("verify", help="Verify textures.hdpack integrity")
    sv.add_argument("pack_dir")
    sv.set_defaults(func=cmd_verify)

    su = sub.add_parser("unpack", help="Restore all .dds files from textures.hdpack")
    su.add_argument("pack_dir")
    su.set_defaults(func=cmd_unpack)

    args = p.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
