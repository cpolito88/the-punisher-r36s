# Phase 1 — Report on The Punisher (PC) executable

Date: 2026-11-02. Tools: `scripts/recon.py` (pefile 2024.8.26, capstone 5.0.7) plus targeted checks.
Items marked **(verified)** come from analysis of the files; items marked **(guess)** still need confirmation.

## Summary

| Question | Answer |
|---|---|
| Can the exe be lifted? | **Yes**: the retail exe is SecuROM-protected, but outside a 20 KB block of CRT code its code is plain; `scripts/prepare_exe.py` rebuilds the rest (section 11, verified) |
| Graphics | **Direct3D 8**, not 9 (verified). Almost all fixed function, only 10 SM 1.1 shaders |
| Input | DirectInput 8, keyboard and mouse (verified) |
| Audio | DirectSound 8 through COM, 3D buffers, decoding through ACM (`msacm32`) (verified) |
| Video | Bink 1.6c (verified) |
| Physics | Havok, statically linked (verified) |
| Threads | No `CreateThread` imported: the game is in practice single-threaded (verified); the one likely exception is the `timeSetEvent` callback (guess) |
| Compiler | MSVC 7.1 (VS .NET 2003) (verified) |

Outcome: **go** (2026-11-02): only the port's files are distributed, everyone uses their own copy of the game and
generates the binary from their own retail exe (see plan.md, Phase 6).

## 1. Identity

| File | Bytes | SHA-1 | Link (UTC) | Role |
|---|---|---|---|---|
| `pun.exe` (retail v1.00) | 4,673,536 | `357f8e68168376ecd4f4ff3b4157f95862ddd0f1` | 2004-12-16 21:05:39 | **Game** (SecuROM-protected) |
| `punisher.exe` | 2,146,304 | `e1294e17647bc4241ad7cba0ceae94642d114282` | 2004-12-16 20:57:04 | MFC launcher (Play/Setup/Update), not needed by the port |
| `updatelauncher.exe` | 229,376 | — | — | Online update (uses `patchw32.dll`, RTPatch 6.00) |

`pun.exe`: i386, GUI, ImageBase `0x400000`, original entry point RVA `0x1dd508` in `.text` (SecuROM moves it, see
section 11), SizeOfImage `0xd053a0`,
**no relocations** (normalization needed, as for NFSU2), no TLS directory, no version info.

Version: `readme.txt` says **v1.00 — Initial Release**.

## 2. Existing versions

| Version | Source | Exe | Status |
|---|---|---|---|
| v1.00 retail (3 CDs, English) | Original ISOs, InstallShield installer | `pun.exe` 4,673,536 bytes, SHA-1 `357f8e68168376ecd4f4ff3b4157f95862ddd0f1` | SecuROM-protected, **but 99% of the code is plain**: see section 11 (verified) |
| Official patches | `updatelauncher.exe` and RTPatch suggest an update channel | — | None found (only a 1.10 patch for the demo) |
| Digital versions | — | — | None known (guess: the game is not on Steam/GOG) |

## 3. Protection

The retail exe is protected by **SecuROM**: three extra sections (`.cyxohx` with the loader code and the entry
point, `.vdms`, `.idata`), a minimal import table, a 20 KB encrypted block and about 200 redirected API calls
(details in section 11). The analysis copy made by `scripts/prepare_exe.py` has no unusual sections left
(`.text`, `.rdata`, `.data`, `.rsrc`), `.text` entropy 6.60 (normal for x86 code), the complete import table
(161 functions), the entry point in the first code section and no SecuROM/SafeDisc/StarForce strings. The rest of
this report describes the analysis copy.

## 4. Compiler

Rich header: C/C++ objects built with **MSVC 7.1 build 3077** (VS .NET 2003), plus some libraries with older
builds (8830, 9178, 9210, 2067, 2179: probably third-party libraries such as Havok, Bink and the DirectX SDK).
Linker 7.10. Structurally similar to NFSU2 (same era, same toolchain).

RTTI: `.?AV` strings not found by the automatic check (guess: RTTI disabled or limited; check in Phase 3).

## 5. Imports of `pun.exe`

| Subsystem | DLL | Functions |
|---|---|---|
| Graphics | `d3d8.dll` | `Direct3DCreate8` (everything else goes through COM interfaces) |
| Input | `DINPUT8.dll` | `DirectInput8Create`; GUIDs found: `IID_IDirectInput8A`, `GUID_SysMouse` |
| Audio | `ole32.dll` | `CoCreateInstance`; GUIDs found: `CLSID_DirectSound8`, `IID_IDirectSound8`, `IID_IDirectSoundBuffer8`, `IID_IDirectSound3DBuffer`, `IID_IDirectSound3DListener` |
| Audio | `MSACM32.dll` | 13 `acm*` functions: compressed audio decoding (format to be found, guess ADPCM or MP3) |
| Audio/timer | `WINMM.dll` | `mmio*` (WAV/RIFF reading), `timeGetTime`, `timeSetEvent`/`timeKillEvent` |
| Video | `binkw32.dll` | 11 functions, including `BinkOpenDirectSound` and `BinkSetSoundTrack` |
| Win32 | `KERNEL32` (89), `USER32` (23), `GDI32` (1), `ADVAPI32` (5, registry) | Small surface |

There is no `dsound.dll`, `d3dx8.dll`, legacy `dinput.dll`, networking or EAX.

## 6. DLLs in the game directory

| File | Origin | Handling |
|---|---|---|
| `binkw32.dll` | RAD Game Tools, Bink 1.6c | Shim: decoding with ffmpeg (`binkvideo`/`binkaudio`, Bink 1) |
| `patchw32.dll` | Pocket Soft RTPatch 6.00 | Only for the updater: ignore |

No game DLL to recompile.

## 7. Recompilation risks

- **x87 FPU**: heavily x87 code (about 92,600 x87 instructions out of about 667,000, only 389 with XMM
  registers). 32 `fldcw` and 24 `fnstcw`: the game changes the FPU precision itself. `D3DCREATE_FPU_PRESERVE`
  exists in D3D8 too: the flags passed to `CreateDevice` must be read in the code (Phase 3). The R36S x87 patches
  (`0004`, `0008`, `0014`) are relevant.
- **Threads**: no `CreateThread`; minimal synchronization (`InterlockedExchange`, 6 `lock` instructions). Risk
  around memory ordering on ARM: **low**. To check: what the `timeSetEvent` callback does (it runs on a system
  thread).
- **SEH**: only the CRT's `SetUnhandledExceptionFilter`/`RaiseException` (guess: no `__try` in the game code).
- **Other**: 217 `rdtsc` (timing/profiling, to map onto a counter), 2 `cpuid`, 34 `in`/20 `out` (almost certainly
  data bytes disassembled as code, to confirm with the catalog). No self-modifying code found (not checked in
  depth). `VirtualProtect` is imported: check its use.
- **Scripting**: no scripting language found; logic driven by `.tbl` tables (51 file names in the code).

## 8. Graphics and performance

- Shaders: `shaders.vpp` (Volition VPP v3 archive, magic `0x51890ACE`) holds **10 precompiled shaders**:
  3 `vs_1_1` (`standard_pc`, `chrome_pc`, `embm_pc`) and 7 `ps_1_1` (chrome, embm, flashbang, slaughter mode,
  charred skin). Everything else is fixed function with hardware T&L.
- Minimum requirements from `readme.txt`: Pentium III 1 GHz, 128 MB RAM, 64 MB DirectX 8.1 card with hardware
  T&L. Recommended: Pentium 4 2 GHz, 256 MB RAM, GeForce 4 / Radeon 8500.
- Compared with NFSU2 (minimum requirements to check: Pentium III 933 MHz, 256 MB RAM, 32 MB card): comparable
  minimum CPU, less RAM, DX8-class GPU. **25 fps on the R36S is plausible but not guaranteed**: Havok and the x87
  code are the expected hot spots.

## 9. Comparison with NFSU2

| Subsystem | Status |
|---|---|
| Guest memory, CRT, base Win32, registry, timers | Already covered by the NFSU2 runtime |
| DirectInput 8 (keyboard, mouse) | To adapt: NFSU2 uses the pad, here emulated mouse and keyboard are needed |
| DirectSound 8 with 3D buffers | To adapt (guess: NFSU2 has a DirectSound shim; check 3D support) |
| ACM (`msacm32`) | **To write** (depends on the audio format) |
| Bink 1 | To write or adapt (ffmpeg) |
| **Direct3D 8** | **To write**: NFSU2's `d3d9_gles` layer is for D3D9. Suggested way: a D3D8→D3D9 layer (like d3d8to9) on top of `d3d9_gles`. The SM 1.1 shaders are few and MojoShader supports them |
| Havok | No shim: it is game code, lifted like the rest |

## 10. Estimate

- 2 MB `.text`, about 667,000 instructions: same order of magnitude as NFSU2 (function count estimate in Phase 3).
- New subsystems: D3D8, ACM, DirectSound 3D, mouse.
- Risks by severity:
  1. SecuROM in the retail exe (solved: section 11).
  2. The D3D8 layer (the biggest new piece of work).
  3. Performance of Havok and of the x87 code on the Cortex-A35.
  4. ACM audio format.

## 11. SecuROM in the retail exe (2026-11-02)

Source: the 3 original CDs (`PUNISHER1`-`3`), InstallShield installer (`data1.hdr`, `data1`-`data4.cab`),
extracted with `unshield` 1.4 in an Ubuntu 22.04 container. Edition: **English** (string table `0009-English`).
The 247 files of `dvd_pc/` are those of an installed copy: the port uses them unchanged.

**Retail `pun.exe`** (verified):
- `.text`, `.rdata`, `.data`, `.rsrc` sections at the usual addresses and sizes (link timestamp `0x41c1f8a3`).
- SecuROM adds `.cyxohx` (loader code, entropy 7.57, holds the entry point), `.vdms` and `.idata`.
- In `.text` two kinds of blocks are altered (21,189 bytes out of 2 MB):
  1. **A 20 KB encrypted block**, `0x5db000`-`0x5dffff` (5 pages), holding the original entry point
     (`0x5dd508`). About 42 functions: the MSVC CRT startup (`GetCommandLineA`, `GetStartupInfoA`,
     `GetVersionExA`, `TlsAlloc`, security cookie initialization with `GetSystemTimeAsFileTime`/
     `QueryPerformanceCounter`) plus some functions touching files and times (`FindFirstFileA`, `DeleteFileA`,
     `GetLocalTime`).
  2. **229 redirected API calls**: 6-byte `call [IAT]` sites that SecuROM replaced with `nop; call stub` or
     pointed at its own table. The original import directory is still intact in `.rdata`.
- The rest of the code (about 1.98 MB out of 2) is plain.

**Consequence for the build**: the port is built from the **retail** exe alone. `scripts/prepare_exe.py` rebuilds
the redirected calls from `config/securom_imports.txt` (an "address → Win32 API" table: metadata, not game code)
and the original import directory, and fills the encrypted block with `int3`; the runtime provides its own
implementations of the CRT functions that lived there (`docs/CRT.md`). **Decision (2026-11-02)**: only the
original retail exe is accepted.
