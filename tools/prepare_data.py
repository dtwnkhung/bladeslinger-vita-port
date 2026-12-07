#!/usr/bin/env python3
"""Prepare legally owned Bladeslinger (Android v1.5.2) game files for PS Vita (BSLG00001).

- Verifies exact byte sizes and SHA-256 checksums of official ARMv7 libunity.so & libmono.so.
- Extracts only the required native libraries, settings.xml, and Managed DLLs.
- Repacks main.29.com.kerosenegames.bsep1free.obb into a 100% STORED ZIP32 archive
  (~1.08 GB) with full CRC-32 verification of every entry for fast Vita I/O.
"""
import argparse
import hashlib
import json
import struct
import sys
import time
import zipfile
import zlib
from pathlib import Path

EXPECTED = {
    "lib/armeabi-v7a/libunity.so": (
        6880024,
        "06e0e5ae528fdb1f18bbfe6f5eea9fb8724cef1d3b6fc91a739d9ba7db01006f",
    ),
    "lib/armeabi-v7a/libmono.so": (
        3815628,
        "4f4dfc34dcb1d231243a6cc20c7ecc84624d600e8cd26faae7cc9a9377b0b404",
    ),
}
OBB_NAME = "main.29.com.kerosenegames.bsep1free.obb"


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def write_stored_zip32(src_zf: zipfile.ZipFile, dst_path: Path):
    """Write a 100% STORED ZIP32 archive (0-byte extra fields for Unity 3.5.7 ZipFile compatibility),
    verifying every entry's CRC-32."""
    infos = src_zf.infolist()
    cd_records = []
    t0 = time.time()
    total_bytes = 0
    count = 0

    tmp_path = dst_path.with_suffix(".obb.tmp")
    with tmp_path.open("wb") as out:
        for info in infos:
            name_bytes = info.filename.encode("utf-8")
            data = src_zf.read(info.filename)
            crc = zlib.crc32(data) & 0xFFFFFFFF
            if crc != info.CRC:
                raise RuntimeError(
                    f"CRC mismatch on {info.filename}: computed 0x{crc:08x} != 0x{info.CRC:08x}"
                )

            lh_offset = out.tell()
            dos_time = (info.date_time[3] << 11) | (info.date_time[4] << 5) | (info.date_time[5] // 2)
            dos_date = ((max(info.date_time[0], 1980) - 1980) << 9) | (info.date_time[1] << 5) | info.date_time[2]
            sz = len(data)

            lfh = struct.pack(
                "<IHHHHHIIIHH",
                0x04034B50,
                20,       # version needed
                0,        # flags
                0,        # method = STORED
                dos_time,
                dos_date,
                crc,
                sz,
                sz,
                len(name_bytes),
                0,        # extra len = 0
            )
            out.write(lfh)
            out.write(name_bytes)
            out.write(data)

            cd_records.append(
                struct.pack(
                    "<IHHHHHHIIIHHHHHII",
                    0x02014B50,
                    20, 20, 0, 0,
                    dos_time, dos_date,
                    crc, sz, sz,
                    len(name_bytes), 0, 0, 0, 0,
                    info.external_attr,
                    lh_offset,
                )
                + name_bytes
            )
            total_bytes += sz
            count += 1

        cd_offset = out.tell()
        for rec in cd_records:
            out.write(rec)
        cd_size = out.tell() - cd_offset
        eocd = struct.pack(
            "<IHHHHIIH",
            0x06054B50,
            0, 0,
            count, count,
            cd_size, cd_offset,
            0,
        )
        out.write(eocd)

    tmp_path.replace(dst_path)
    dt = time.time() - t0
    print(
        f"[OK] Repacked OBB: {count} entries, 100% STORED ZIP32, "
        f"{dst_path.stat().st_size / (1024*1024):.1f} MiB ({total_bytes / (1024*1024):.1f} MiB payload) in {dt:.1f}s"
    )
    return count, total_bytes


def find_obb_member(outer: zipfile.ZipFile) -> str:
    for name in outer.namelist():
        if name.endswith(".obb"):
            return name
    raise RuntimeError(f"No .obb file found inside archive (expected {OBB_NAME})")


def main() -> int:
    ap = argparse.ArgumentParser(
        description="Prepare legally owned Bladeslinger (Android v1.5.2) files for PS Vita"
    )
    ap.add_argument(
        "--apk",
        required=True,
        help="Path to your legally obtained Bladeslinger v1.5.2 Android .apk",
    )
    ap.add_argument(
        "--obb",
        "--obb-zip",
        dest="obb",
        required=True,
        help="Path to main.29.com.kerosenegames.bsep1free.obb (or a .zip containing it)",
    )
    ap.add_argument(
        "--out",
        "--out-dir",
        dest="out",
        default="bladeslinger_data",
        help="Output folder to copy to ux0:data/bladeslinger/ (default: ./bladeslinger_data)",
    )
    ap.add_argument("--force", action="store_true", help="Rebuild OBB even if already present")
    args = ap.parse_args()

    apk_path = Path(args.apk).resolve()
    obb_src = Path(args.obb).resolve()
    out_dir = Path(args.out)

    if not apk_path.is_file():
        print(f"[ERR] APK not found: {apk_path}", file=sys.stderr)
        return 1
    if not obb_src.is_file():
        print(f"[ERR] OBB/ZIP not found: {obb_src}", file=sys.stderr)
        return 1

    out_dir.mkdir(parents=True, exist_ok=True)
    for sub in ("files", "shader_cache", "assets/bin/Data/Managed"):
        (out_dir / sub).mkdir(parents=True, exist_ok=True)

    # 1. Verify & extract official ARMv7 libunity.so and libmono.so from APK
    manifest = {"title_id": "BSLG00001", "files": {}}
    with zipfile.ZipFile(apk_path, "r") as azf:
        for arc_name, (exp_sz, exp_sha) in EXPECTED.items():
            blob = azf.read(arc_name)
            got_sha = sha256_bytes(blob)
            if len(blob) != exp_sz or got_sha != exp_sha:
                print(
                    f"[ERR] {arc_name} mismatch: size={len(blob)} (exp {exp_sz}), sha={got_sha} (exp {exp_sha})",
                    file=sys.stderr,
                )
                return 1
            dst = out_dir / Path(arc_name).name
            dst.write_bytes(blob)
            manifest["files"][dst.name] = {"size": len(blob), "sha256": got_sha}
            print(f"[OK] Verified & copied {dst.name} ({len(blob):,} B, sha256={got_sha[:16]}...)")

        if "assets/bin/Data/settings.xml" in azf.namelist():
            (out_dir / "assets/bin/Data/settings.xml").write_bytes(
                azf.read("assets/bin/Data/settings.xml")
            )

    # 2. Repack OBB to 100% STORED ZIP32 & extract Managed DLLs
    obb_dst = out_dir / OBB_NAME
    if obb_dst.is_file() and not args.force:
        with zipfile.ZipFile(obb_dst, "r") as check_zf:
            defl = sum(1 for i in check_zf.infolist() if i.compress_type != 0)
            if defl == 0 and len(check_zf.infolist()) > 0:
                print(f"[OK] Existing STORED OBB valid ({obb_dst}, {len(check_zf.infolist())} entries, 0 Deflate)")
                manifest["obb"] = {
                    "entries": len(check_zf.infolist()),
                    "stored": True,
                    "size": obb_dst.stat().st_size,
                }
                for name in check_zf.namelist():
                    if name.startswith("assets/bin/Data/Managed/") and name.endswith(".dll"):
                        (out_dir / name).write_bytes(check_zf.read(name))
                (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2))
                return 0

    def process_obb_zipfile(ozf: zipfile.ZipFile):
        count, payload = write_stored_zip32(ozf, obb_dst)
        manifest["obb"] = {
            "entries": count,
            "payload_bytes": payload,
            "stored": True,
            "size": obb_dst.stat().st_size,
        }
        dll_cnt = 0
        for name in ozf.namelist():
            if name.startswith("assets/bin/Data/Managed/") and name.endswith(".dll"):
                (out_dir / name).write_bytes(ozf.read(name))
                dll_cnt += 1
        print(f"[OK] Extracted {dll_cnt} Managed DLLs to assets/bin/Data/Managed/")

    if obb_src.suffix.lower() == ".obb":
        with zipfile.ZipFile(obb_src, "r") as ozf:
            process_obb_zipfile(ozf)
    else:
        with zipfile.ZipFile(obb_src, "r") as outer:
            inner_name = find_obb_member(outer)
            with outer.open(inner_name, "r") as inner_fp:
                tmp_in = out_dir / "_src_obb.tmp"
                with tmp_in.open("wb") as tf:
                    while True:
                        buf = inner_fp.read(4 * 1024 * 1024)
                        if not buf:
                            break
                        tf.write(buf)
                try:
                    with zipfile.ZipFile(tmp_in, "r") as ozf:
                        process_obb_zipfile(ozf)
                finally:
                    if tmp_in.exists():
                        tmp_in.unlink()

    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2))
    print(f"[OK] Prepared Bladeslinger data in {out_dir}")
    print("Next step: copy the contents of this directory into ux0:data/bladeslinger/ on your PS Vita.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
