#!/usr/bin/env python3
"""Phase 1 — static reconnaissance of an x86-32 PE executable.

Usage:  uv run scripts/recon.py work/Punisher.exe [--dll-dir DIR] > work/recon.md

Prints Markdown: identity (hashes, PE header, version info), sections with entropy,
protection hints, Rich header (MSVC version), imports grouped by subsystem,
DLLs in the game directory, known middleware strings.

Everything the script reports is a HINT to confirm (see plan.md, "Do not make things up").
The output contains game data: keep it in work/, not in the repo.
"""
from __future__ import annotations

import argparse
import collections
import datetime as dt
import hashlib
import math
import re
import sys
from pathlib import Path

import pefile

# --- Known signatures ---------------------------------------------------------------------------

# Section names typical of protections and packers (case-insensitive prefix match).
PROTECTION_SECTIONS = {
    ".securom": "SecuROM",
    ".cms_t": "SecuROM",
    ".cms_d": "SecuROM",
    "stxt": "SafeDisc",
    ".sforce": "StarForce",
    ".ps4": "StarForce (guess)",
    "upx": "UPX",
    ".aspack": "ASPack",
    ".adata": "ASPack/ASProtect",
    ".petite": "Petite",
    ".themida": "Themida",
    ".winlice": "WinLicense",
    ".vmp": "VMProtect",
    ".enigma": "Enigma",
    ".pec": "PECompact",
}

# Imported DLLs that point to a protection.
PROTECTION_IMPORTS = {
    "protect.dll": "StarForce",
    "dplayerx.dll": "SafeDisc",
    "drvmgt.dll": "SafeDisc",
    "secdrv.sys": "SafeDisc",
    "paul.dll": "SecuROM (guess)",
}

# Strings in the file that point to a protection or middleware. Hints only.
SIGNATURE_STRINGS = {
    b"SecuROM": "SecuROM",
    b"Sony DADC": "SecuROM",
    b"BoG_ *90.0&!!  Yy>": "SafeDisc",
    b"StarForce": "StarForce",
    b"Protection Technology": "StarForce (guess)",
    b"Havok": "Havok",
    b"hkBase": "Havok",
    b"Bink": "Bink",
    b"RAD Game Tools": "RAD Game Tools (Bink/Miles)",
    b"Miles Sound System": "Miles",
    b"AIL_": "Miles (AIL_ API)",
    b"lua_": "Lua (C API)",
    b"Lua 5.": "Lua",
    b"FMOD": "FMOD",
    b"OpenAL": "OpenAL",
    b"Ogg": "Ogg (guess)",
    b"vorbis": "Vorbis",
    b"zlib": "zlib",
    b"GameSpy": "GameSpy",
    b"PhysX": "PhysX",
    b"NovodeX": "NovodeX (PhysX)",
    b"D3DX": "D3DX",
    b"vs_1_1": "Shader vs_1_1",
    b"vs_2_0": "Shader vs_2_0",
    b"vs_3_0": "Shader vs_3_0",
    b"ps_1_1": "Shader ps_1_1",
    b"ps_1_4": "Shader ps_1_4",
    b"ps_2_0": "Shader ps_2_0",
    b"ps_3_0": "Shader ps_3_0",
    b".?AV": "RTTI C++ (type descriptor)",
}

# Imported DLLs grouped by subsystem.
SUBSYSTEMS = [
    ("Graphics", re.compile(r"^(d3d\d*|d3dx\d*_?\d*|ddraw|opengl32|glu32|dxgi)\.dll$", re.I)),
    ("Input", re.compile(r"^(dinput8?|xinput.*)\.dll$", re.I)),
    ("Audio", re.compile(r"^(dsound|winmm|mss32|eax|openal32|fmod.*|wrap_oal|xaudio.*)\.dll$", re.I)),
    ("Video", re.compile(r"^(binkw32|smackw32|msvfw32|avifil32|quartz|strmiids)\.dll$", re.I)),
    ("Network", re.compile(r"^(ws2_32|wsock32|wininet|dplayx|iphlpapi)\.dll$", re.I)),
    ("CRT", re.compile(r"^(msvcr\d*|msvcp\d*|msvcrt)\.dll$", re.I)),
    ("Win32 base", re.compile(r"^(kernel32|user32|gdi32|advapi32|shell32|ole32|oleaut32|version|"
                              r"comctl32|comdlg32|shlwapi|imm32|rpcrt4)\.dll$", re.I)),
]

# Rich header: MSVC compiler "build" -> version (partial list; the rest must be identified by hand).
MSVC_BUILDS = {
    8168: "VC++ 6.0",
    8447: "VC++ 6.0 SP5/SP6",
    8804: "VC++ 6.0 SP6 (processor pack)",
    9466: "VC++ 7.0 (VS .NET 2002)",
    3077: "VC++ 7.1 (VS .NET 2003)",
    3052: "VC++ 7.1 (Toolkit 2003)",
    6030: "VC++ 7.1 SP1 (VS .NET 2003)",
    50327: "VC++ 8.0 beta",
    50727: "VC++ 8.0 (VS 2005)",
    21022: "VC++ 9.0 (VS 2008)",
    30729: "VC++ 9.0 SP1 (VS 2008)",
}


# --- Utilities ----------------------------------------------------------------------------------

def entropy(data: bytes) -> float:
    if not data:
        return 0.0
    counts = collections.Counter(data)
    n = len(data)
    return -sum(c / n * math.log2(c / n) for c in counts.values())


def section_flags(ch: int) -> str:
    flags = []
    if ch & 0x20000000:
        flags.append("X")
    if ch & 0x40000000:
        flags.append("R")
    if ch & 0x80000000:
        flags.append("W")
    if ch & 0x00000020:
        flags.append("code")
    if ch & 0x00000040:
        flags.append("idata")
    if ch & 0x00000080:
        flags.append("udata")
    return " ".join(flags)


def section_name(s) -> str:
    return s.Name.rstrip(b"\x00").decode("latin-1")


def md_table(headers: list[str], rows: list[list]) -> str:
    out = ["| " + " | ".join(headers) + " |", "|" + "---|" * len(headers)]
    out += ["| " + " | ".join(str(c) for c in r) + " |" for r in rows]
    return "\n".join(out)


# --- Report sections ----------------------------------------------------------------------------

def report_identity(path: Path, data: bytes, pe: pefile.PE) -> str:
    fh, oh = pe.FILE_HEADER, pe.OPTIONAL_HEADER
    ts = dt.datetime.fromtimestamp(fh.TimeDateStamp, dt.timezone.utc)
    rows = [
        ["File", path.name],
        ["Size", f"{len(data):,} bytes"],
        ["SHA-1", hashlib.sha1(data).hexdigest()],
        ["SHA-256", hashlib.sha256(data).hexdigest()],
        ["Machine", f"{fh.Machine:#06x}" + (" (i386)" if fh.Machine == 0x14C else " (NOT i386!)")],
        ["Link timestamp", f"{ts:%Y-%m-%d %H:%M:%S} UTC ({fh.TimeDateStamp:#x})"],
        ["Linker", f"{oh.MajorLinkerVersion}.{oh.MinorLinkerVersion}"],
        ["Subsystem", f"{oh.Subsystem} ({pefile.SUBSYSTEM_TYPE.get(oh.Subsystem, '?')})"],
        ["ImageBase", f"{oh.ImageBase:#x}"],
        ["EntryPoint (RVA)", f"{oh.AddressOfEntryPoint:#x}"],
        ["SizeOfImage", f"{oh.SizeOfImage:#x}"],
        ["Relocations", "present" if pe.OPTIONAL_HEADER.DATA_DIRECTORY[5].Size else "absent (stripped)"],
        ["TLS directory", "present" if pe.OPTIONAL_HEADER.DATA_DIRECTORY[9].Size else "absent"],
    ]
    overlay = pe.get_overlay_data_start_offset()
    if overlay is not None:
        rows.append(["Overlay", f"{len(data) - overlay:,} bytes at offset {overlay:#x}"])
    out = "## Identity\n\n" + md_table(["Field", "Value"], rows)

    vi_rows = []
    for fi in getattr(pe, "FileInfo", []) or []:
        for entry in fi:
            for st in getattr(entry, "StringTable", []) or []:
                for k, v in st.entries.items():
                    vi_rows.append([k.decode("latin-1"), v.decode("latin-1", "replace")])
    if vi_rows:
        out += "\n\n### Version info\n\n" + md_table(["Key", "Value"], vi_rows)
    return out


def report_sections(pe: pefile.PE) -> tuple[str, list[str]]:
    rows, hints = [], []
    ep = pe.OPTIONAL_HEADER.AddressOfEntryPoint
    ep_section = None
    for s in pe.sections:
        name = section_name(s)
        raw = s.get_data()
        e = entropy(raw)
        rows.append([f"`{name}`", f"{s.VirtualAddress:#x}", f"{s.Misc_VirtualSize:#x}",
                     f"{s.SizeOfRawData:#x}", f"{e:.2f}", section_flags(s.Characteristics)])
        if s.contains_rva(ep):
            ep_section = name
        for prefix, prot in PROTECTION_SECTIONS.items():
            if name.lower().startswith(prefix):
                hints.append(f"Section `{name}`: typical of **{prot}**")
        if s.Characteristics & 0x20000000 and e > 7.2:
            hints.append(f"Executable section `{name}` with entropy {e:.2f}: probably encrypted or compressed code")
        if s.Characteristics & 0x20000000 and s.SizeOfRawData == 0 and s.Misc_VirtualSize > 0:
            hints.append(f"Executable section `{name}` empty on disk: filled at run time (packer)")
    first_code = next((section_name(s) for s in pe.sections if s.Characteristics & 0x20000000), None)
    if ep_section != first_code:
        hints.append(f"Entry point in `{ep_section}`, not in the first code section `{first_code}`: "
                     "typical of a protection loader")
    out = "## Sections\n\n" + md_table(["Name", "VA", "VSize", "RawSize", "Entropy", "Flags"], rows)
    out += f"\n\nEntry point in section `{ep_section}`."
    return out, hints


def report_rich(pe: pefile.PE) -> str:
    rich = pe.parse_rich_header()
    if not rich:
        return "## Rich header\n\nAbsent (exe not built by MSVC, or header removed)."
    vals = rich["values"]
    rows = []
    for i in range(0, len(vals), 2):
        comp, count = vals[i], vals[i + 1]
        prod, build = comp >> 16, comp & 0xFFFF
        rows.append([f"{prod:#x}", build, MSVC_BUILDS.get(build, "?"), count])
    rows.sort(key=lambda r: -r[3])
    return ("## Rich header\n\n"
            "Product id and build of the MSVC tools that produced the linked objects.\n\n"
            + md_table(["Product", "Build", "Version (if known)", "Objects"], rows))


def report_imports(pe: pefile.PE) -> tuple[str, list[str]]:
    hints = []
    if not hasattr(pe, "DIRECTORY_ENTRY_IMPORT"):
        return "## Imports\n\nNo import table: **strong hint of a packer/protection**.", \
               ["Import table missing"]
    groups: dict[str, list] = collections.defaultdict(list)
    total = 0
    for entry in pe.DIRECTORY_ENTRY_IMPORT:
        dll = entry.dll.decode("latin-1")
        funcs = [(imp.name.decode("latin-1") if imp.name else f"#ord{imp.ordinal}") for imp in entry.imports]
        total += len(funcs)
        group = next((g for g, rx in SUBSYSTEMS if rx.match(dll)), "Other")
        groups[group].append((dll, funcs))
        if dll.lower() in PROTECTION_IMPORTS:
            hints.append(f"Imports `{dll}`: typical of **{PROTECTION_IMPORTS[dll.lower()]}**")
    if total < 30:
        hints.append(f"Only {total} imported functions: minimal import table, possible packer")
    order = [g for g, _ in SUBSYSTEMS] + ["Other"]
    out = [f"## Imports\n\n{total} functions from {sum(len(v) for v in groups.values())} DLLs."]
    for g in order:
        if g not in groups:
            continue
        out.append(f"\n### {g}\n")
        for dll, funcs in groups[g]:
            out.append(f"- **{dll}** ({len(funcs)}): " + ", ".join(f"`{f}`" for f in sorted(funcs)))
    if hasattr(pe, "DIRECTORY_ENTRY_DELAY_IMPORT"):
        out.append("\n### Delay-load\n")
        for entry in pe.DIRECTORY_ENTRY_DELAY_IMPORT:
            funcs = [(imp.name.decode("latin-1") if imp.name else f"#ord{imp.ordinal}") for imp in entry.imports]
            out.append(f"- **{entry.dll.decode('latin-1')}** ({len(funcs)}): "
                       + ", ".join(f"`{f}`" for f in sorted(funcs)))
    return "\n".join(out), hints


def report_strings(data: bytes) -> tuple[str, list[str]]:
    hits = []
    hints = []
    for needle, label in SIGNATURE_STRINGS.items():
        count = data.count(needle)
        if count:
            hits.append([f"`{needle.decode('latin-1')}`", label, count])
            if label.split(" ")[0] in ("SecuROM", "SafeDisc", "StarForce"):
                hints.append(f"String `{needle.decode('latin-1')}` found: hint of **{label}**")
    # DLL names quoted as strings (loaded with LoadLibrary, not in the import table).
    dlls = sorted({m.decode("latin-1").lower() for m in re.findall(rb"[A-Za-z0-9_]{3,32}\.dll", data, re.I)})
    out = "## Notable strings\n\n"
    out += md_table(["String", "Points to", "Occurrences"], hits) if hits else "No known signature found."
    out += "\n\n### DLL names quoted in the file\n\nThey include those loaded dynamically with `LoadLibrary`.\n\n"
    out += ", ".join(f"`{d}`" for d in dlls) if dlls else "None."
    return out, hints


def report_dll_dir(dll_dir: Path) -> str:
    rows = []
    for p in sorted(dll_dir.iterdir(), key=lambda p: p.name.lower()):
        if p.suffix.lower() not in (".dll", ".asi", ".flt", ".m3d"):
            continue
        data = p.read_bytes()
        company = product = version = ""
        try:
            dpe = pefile.PE(data=data, fast_load=True)
            dpe.parse_data_directories(directories=[pefile.DIRECTORY_ENTRY["IMAGE_DIRECTORY_ENTRY_RESOURCE"]])
            for fi in getattr(dpe, "FileInfo", []) or []:
                for entry in fi:
                    for st in getattr(entry, "StringTable", []) or []:
                        e = {k.decode("latin-1"): v.decode("latin-1", "replace") for k, v in st.entries.items()}
                        company = company or e.get("CompanyName", "")
                        product = product or e.get("ProductName", "")
                        version = version or e.get("FileVersion", "")
        except pefile.PEFormatError:
            company = "(not PE)"
        rows.append([p.name, f"{len(data):,}", company, product, version,
                     hashlib.sha1(data).hexdigest()[:12]])
    return ("## DLLs in the game directory\n\n"
            + (md_table(["File", "Bytes", "Company", "Product", "Version", "SHA-1 (12)"], rows)
               if rows else "No DLL found."))


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("exe", type=Path)
    ap.add_argument("--dll-dir", type=Path, help="game directory whose bundled DLLs to list")
    args = ap.parse_args()

    data = args.exe.read_bytes()
    pe = pefile.PE(data=data)

    parts = [f"# Reconnaissance of `{args.exe.name}`",
             "_Generated by `scripts/recon.py`. Every hint must be confirmed before being reported as fact._"]
    hints: list[str] = []
    parts.append(report_identity(args.exe, data, pe))
    sec, h = report_sections(pe); parts.append(sec); hints += h
    parts.append(report_rich(pe))
    imp, h = report_imports(pe); parts.append(imp); hints += h
    strs, h = report_strings(data); parts.append(strs); hints += h
    if args.dll_dir:
        parts.append(report_dll_dir(args.dll_dir))

    verdict = ("## Protection hints\n\n" + "\n".join(f"- {x}" for x in hints)
               if hints else "## Protection hints\n\nNo hint found by the automatic checks "
                             "(this does not rule out a protection: check the entry point by hand).")
    parts.insert(2, verdict)
    print("\n\n".join(parts))
    return 0


if __name__ == "__main__":
    sys.exit(main())
