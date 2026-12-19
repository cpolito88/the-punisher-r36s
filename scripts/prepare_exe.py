#!/usr/bin/env python3
"""Creates the ANALYSIS copy of pun.exe from the RETAIL v1.00 exe (SecuROM-protected).

Usage:  uv run scripts/prepare_exe.py <retail pun.exe> [-o work/punisher.analysis.exe]

The original is never modified. The analysis copy:
  1. has the original import directory (still intact in .rdata) back in the data directory;
  2. has the 229 sites of config/securom_imports.txt rewritten as `call dword ptr [IAT slot]`, with the slot
     found from the import's NAME in the original table (no game byte comes from the project);
  3. has the encrypted block (config: ENCRYPTED_BLOCK) filled with `int3`: its content (MSVC CRT) is
     replaced by native runtime implementations, not lifted;
  4. has the sections SecuROM added zeroed and non-executable, and the entry point set back to the original
     one, so pcrecomp's tools see only the game's code (SecuROM's data holds pointers into the game's code
     that, read as vtables, would give false seeds).

"""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

import pefile

ROOT = Path(__file__).resolve().parent.parent
RETAIL_SHA1 = "357f8e68168376ecd4f4ff3b4157f95862ddd0f1"
IMPORT_DIR = (0x21C480, 0xDC)            # RVA and size of the original import directory
ORIGINAL_EP_RVA = 0x1DD508               # original entry point (inside the encrypted block)
ENCRYPTED_BLOCK = (0x5DB000, 0x5E0000)   # VA [start, end)
SECUROM_SECTIONS = (".cyxohx", ".vdms", ".idata")
FORM_BYTES = {"call": b"\xff\x15"}
SCN_MEM_EXECUTE, SCN_CNT_CODE = 0x20000000, 0x00000020


def load_sites(path: Path) -> list[tuple[int, str, int, str]]:
    sites = []
    for line in path.read_text().splitlines():
        if not line.strip() or line.startswith("#"):
            continue
        va, form, ln, name = line.split()
        sites.append((int(va, 16), form, int(ln), name))
    return sites


def die(msg: str) -> None:
    sys.exit(f"ERROR: {msg}")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("retail", type=Path)
    ap.add_argument("-o", "--output", type=Path, default=ROOT / "work" / "punisher.analysis.exe")
    ap.add_argument("--sites", type=Path, default=ROOT / "config" / "securom_imports.txt")
    args = ap.parse_args()

    data = bytearray(args.retail.read_bytes())
    sha1 = hashlib.sha1(data).hexdigest()
    if sha1 != RETAIL_SHA1:
        die(f"{args.retail} is not retail pun.exe v1.00 (SHA-1 {sha1}, expected {RETAIL_SHA1})")

    pe = pefile.PE(data=bytes(data))
    ib = pe.OPTIONAL_HEADER.ImageBase

    def off(va: int) -> int:
        return pe.get_offset_from_rva(va - ib)

    # 1. original import directory
    imp = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IMPORT"]]
    iatd = pe.OPTIONAL_HEADER.DATA_DIRECTORY[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_IAT"]]
    imp.VirtualAddress, imp.Size = IMPORT_DIR
    iatd.VirtualAddress, iatd.Size = 0, 0

    # 4. SecuROM sections non-executable, original entry point
    for s in pe.sections:
        if s.Name.rstrip(b"\0").decode() in SECUROM_SECTIONS:
            s.Characteristics &= ~(SCN_MEM_EXECUTE | SCN_CNT_CODE)
    pe.OPTIONAL_HEADER.AddressOfEntryPoint = ORIGINAL_EP_RVA
    data = bytearray(pe.write())

    # original import table: name -> IAT slot
    pe2 = pefile.PE(data=bytes(data))
    if not hasattr(pe2, "DIRECTORY_ENTRY_IMPORT"):
        die("the original import directory cannot be read")
    slot_of = {}
    for e in pe2.DIRECTORY_ENTRY_IMPORT:
        dll = e.dll.decode().lower()
        for i in e.imports:
            slot_of[f"{dll}!{i.name.decode() if i.name else '#%d' % i.ordinal}"] = i.address
    iat_lo, iat_hi = min(slot_of.values()), max(slot_of.values()) + 4

    # 2. redirected sites
    sites = load_sites(args.sites)
    for va, form, ln, name in sites:
        if name not in slot_of:
            die(f"{va:#x}: import {name} missing from the original table")
        o = off(va)
        cur = bytes(data[o:o + ln])
        new = FORM_BYTES[form] + struct.pack("<I", slot_of[name])
        if len(new) != ln:
            die(f"{va:#x}: length {ln} not valid for form {form}")
        if cur == new:
            die(f"{va:#x}: already in the original form, this is not the expected exe")
        # consistency check: the site must hold a SecuROM redirection, i.e. a relative call
        # (e8) or a call [mem] to an address outside the original IAT
        if not (0xE8 in cur[:2] or (cur[:2] == b"\xff\x15" and
                                    not iat_lo <= struct.unpack_from("<I", cur, 2)[0] < iat_hi)):
            die(f"{va:#x}: unexpected content {cur.hex()}")
        data[o:o + ln] = new

    # 3. encrypted block -> int3
    o0, o1 = off(ENCRYPTED_BLOCK[0]), off(ENCRYPTED_BLOCK[1] - 1) + 1
    data[o0:o1] = b"\xcc" * (o1 - o0)

    # 4b. SecuROM sections' content zeroed (same size and layout)
    for s in pe.sections:
        if s.Name.rstrip(b"\0").decode() in SECUROM_SECTIONS:
            a, n = s.PointerToRawData, s.SizeOfRawData
            data[a:a + n] = bytes(n)

    # header checksum updated
    pe3 = pefile.PE(data=bytes(data))
    pe3.OPTIONAL_HEADER.CheckSum = pe3.generate_checksum()
    out = pe3.write()
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_bytes(out)
    print(f"{len(sites)} sites rebuilt, encrypted block {ENCRYPTED_BLOCK[0]:#x}-{ENCRYPTED_BLOCK[1]:#x} "
          f"neutralized -> {args.output}")
    print(f"analysis SHA-1 {hashlib.sha1(out).hexdigest()}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
