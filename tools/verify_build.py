#!/usr/bin/env python3
"""Post-build static validator for Bladeslinger PS Vita (BSLG00001) ELF and VPK."""
import argparse
import os
import re
import struct
import subprocess
import sys
import xml.etree.ElementTree as ET
import zipfile
from pathlib import Path

REQUIRED_PNGS = {
    "sce_sys/icon0.png": (128, 128, True),
    "sce_sys/pic0.png": (960, 544, False),
    "sce_sys/livearea/contents/bg.png": (840, 500, False),
    "sce_sys/livearea/contents/startup.png": (280, 158, True),
}


def parse_png(data: bytes):
    if len(data) < 33 or data[:8] != b"\x89PNG\r\n\x1a\n":
        return None, "invalid PNG signature"
    pos = 8
    w = h = bit_depth = color_type = None
    has_trns = False
    while pos + 8 <= len(data):
        clen, ctype = struct.unpack(">I4s", data[pos : pos + 8])
        cdata = data[pos + 8 : pos + 8 + clen]
        pos += 12 + clen
        if ctype == b"IHDR" and len(cdata) >= 13:
            w, h, bit_depth, color_type = struct.unpack(">IIBB", cdata[:10])
        elif ctype == b"tRNS":
            has_trns = True
        elif ctype == b"IEND":
            break
    if w is None:
        return None, "missing IHDR"
    return {"w": w, "h": h, "bit_depth": bit_depth, "color_type": color_type, "has_trns": has_trns}, None


def parse_sfo(data: bytes):
    if len(data) < 20 or data[:4] != b"\x00PSF":
        return None, "invalid param.sfo magic"
    _, key_off, data_off, count = struct.unpack_from("<IIII", data, 4)
    out = {}
    for i in range(count):
        koff, fmt, dlen, _dmax, doff = struct.unpack_from("<HHIII", data, 20 + i * 16)
        kend = data.index(b"\x00", key_off + koff)
        key = data[key_off + koff : kend].decode("utf-8", "replace")
        raw = data[data_off + doff : data_off + doff + dlen]
        out[key] = struct.unpack_from("<I", raw, 0)[0] if (fmt == 0x0404 and len(raw) >= 4) else raw.rstrip(b"\x00").decode("utf-8", "replace")
    return out, None


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--build-dir", default="build_vita")
    args = ap.parse_args()
    bdir = Path(args.build_dir)
    elf = bdir / "bladeslinger_vita"
    vpk = bdir / "bladeslinger_vita.vpk"
    nm_bin = os.path.join(os.environ.get("VITASDK", str(Path.home() / "vitasdk")), "bin", "arm-vita-eabi-nm")

    errors = []
    if not elf.is_file():
        errors.append(f"ELF missing: {elf}")
    else:
        p = subprocess.run([nm_bin, "-u", str(elf)], capture_output=True, text=True)
        undef = [l.strip() for l in p.stdout.splitlines() if re.match(r"^\s*U\s+", l)]
        if undef:
            errors.append(f"Unresolved ELF symbols ({len(undef)}): " + ", ".join(undef[:10]))
        else:
            print(f"[OK] ELF {elf}: 0 unresolved strong imports")
        p_all = subprocess.run([nm_bin, str(elf)], capture_output=True, text=True)
        if "invoke_splashscreen" in p_all.stdout:
            errors.append("vitaGL splashscreen symbol 'invoke_splashscreen' linked (rebuild vitaGL with NO_SPLASHSCREEN=1)")
        else:
            print("[OK] ELF vitaGL check: NO_SPLASHSCREEN verified (invoke_splashscreen absent)")

    if not vpk.is_file():
        errors.append(f"VPK missing: {vpk}")
    else:
        with zipfile.ZipFile(vpk, "r") as zf:
            bad = zf.testzip()
            if bad:
                errors.append(f"Corrupt VPK entry: {bad}")
            names = set(zf.namelist())
            if "eboot.bin" not in names or zf.read("eboot.bin")[:4] != b"SCE\x00":
                errors.append("Missing or invalid SELF eboot.bin")
            else:
                print(f"[OK] eboot.bin SELF valid ({len(zf.read('eboot.bin')):,} B)")
            if "sce_sys/param.sfo" not in names:
                errors.append("Missing sce_sys/param.sfo")
            else:
                sfo, err = parse_sfo(zf.read("sce_sys/param.sfo"))
                if err:
                    errors.append(err)
                else:
                    if sfo.get("TITLE_ID") != "BSLG00001":
                        errors.append(f"TITLE_ID={sfo.get('TITLE_ID')} != BSLG00001")
                    if sfo.get("ATTRIBUTE2") != 12:
                        errors.append(f"ATTRIBUTE2={sfo.get('ATTRIBUTE2')} != 12")
                    print(f"[OK] param.sfo TITLE_ID={sfo.get('TITLE_ID')} ATTRIBUTE2={sfo.get('ATTRIBUTE2')} TITLE={sfo.get('TITLE')!r}")
            for png_name, (ew, eh, allow_trns) in REQUIRED_PNGS.items():
                if png_name not in names:
                    errors.append(f"Missing {png_name}")
                    continue
                info, err = parse_png(zf.read(png_name))
                if err:
                    errors.append(f"{png_name}: {err}")
                elif (info["w"], info["h"]) != (ew, eh) or info["color_type"] != 3 or info["bit_depth"] != 8:
                    errors.append(f"{png_name}: bad format {info}")
                elif not allow_trns and info["has_trns"]:
                    errors.append(f"{png_name}: unexpected tRNS chunk")
                else:
                    print(f"[OK] {png_name}: {ew}x{eh} 8-bit indexed PNG")
            if "sce_sys/livearea/contents/template.xml" not in names:
                errors.append("Missing template.xml")
            else:
                ET.fromstring(zf.read("sce_sys/livearea/contents/template.xml"))
                print("[OK] template.xml valid XML")

    if errors:
        for e in errors:
            print(f"[FAIL] {e}", file=sys.stderr)
        return 1
    print("[PASS] Static build verification succeeded.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
