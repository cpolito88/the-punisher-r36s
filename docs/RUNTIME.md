# Runtime choice (Phase 4)

Comparison of 2026-11-03 between the two candidate runtimes for running the lifted code of `pun.exe` off
Windows (desktop Linux x86-64 host, then R36S aarch64).

## The candidates

**A. NFSU2-R36S runtime** (`android/app/src/main/cpp/` + `ports/r36s/`, MIT)
- `guest_runtime.cpp` plus 15 `.inc` files (about 12,000 lines, about 90 KB for the main file alone), born for
  Android and reused for the R36S. Win32 implemented "by hand" for what NFSU2 needs.
- Tightly bound to NFSU2: 199 references to symbols and addresses of `SPEED2.EXE` (`nfs_exe_addr.h`, variants,
  widescreen, world culling).
- Strengths: already proven on the R36S at 25-30 fps; parallel guest threads (per-thread CPU state); DirectInput 8;
  D3D9 render thread; glibc compatibility for ArkOS; PortMaster packaging.
- Lacks: DirectSound (NFSU2 does not use it), Bink, ACM, D3D8, 3D sound.

**B. pcrecomp HEAD's `win32hle`** (`runtime/win32hle/`, commit `ef3f0da`, MIT)
- Generic, modular Win32 (about 15,500 lines in 30 files), meant for any lifted exe: kernel32 (files, heap,
  virtual memory, synchronization, TLS, threads), user32 (windows, messages, dialogs), gdi32, advapi32 (registry),
  ole32 (`CoCreateInstance`), winmm (`timeSetEvent` on threads), **dsound** on SDL2, **Bink** on ffmpeg, Miles,
  wsock32, PE loader, Windows paths on a case-insensitive view of a POSIX disk.
- 12 automatic selftests.
- "Based" guest memory: the game's 4 GB in a single block of the 64-bit host (works on x86-64 and arm64).
- Guest threads serialized by a machine lock (hand-over at every import and backward jump): for The Punisher,
  which creates no threads, this is not a limitation.
- Lacks: D3D8, DirectInput 8, ACM, 3D sound.

## Compatibility with our lifted code (pcrecomp `35548b8` + R36S patches)

Tested by building `win32hle` against our `recomp32` headers:
- **a single incompatibility**: the SSE state is called `V128` in our headers and `xmm_t` in HEAD. It is solved
  with a two-line header (`typedef V128 xmm_t;`);
- with that header **all 12 selftests pass** in 64-bit based mode (Ubuntu 22.04, GCC 11, SDL2).

## What The Punisher needs and who covers it

| Subsystem | A (NFSU2) | B (win32hle) | To write anyway |
|---|---|---|---|
| kernel32, user32, gdi32, advapi32 | partial, tailored to NFSU2 | yes, generic | — |
| ole32 `CoCreateInstance` (for DirectSound) | no | yes | — |
| winmm `timeSetEvent`, `mmio*` | `timeSetEvent` yes | `timeSetEvent` yes, `mmio*` to check | `mmio*` if needed |
| DirectSound 8 with 3D buffers | no | yes, without 3D | 3D extension |
| ACM (`msacm32`) | no | no | yes |
| Bink 1.6c | no | yes (ffmpeg) | — |
| DirectInput 8 (keyboard, mouse) | yes (pad) | no | yes, or port from A |
| Direct3D 8 | no (D3D9→GLES) | no (software DirectX 6 only) | **yes**, on top of A's `d3d9_gles` |
| Native CRT | no (NFSU2 lifts the CRT) | partial (`kernel32_crt.c`) | **yes** (`docs/CRT.md`) |
| R36S: ArkOS glibc, gamepad, packaging, PGO | yes | no | taken from A |

## Recommendation

**Hybrid, with B as the base:**
- **`win32hle`** (pcrecomp `ef3f0da`, copied into the repo with the compatibility header) as the Win32 and guest
  runtime: it is generic, tested, already covers DirectSound, Bink, COM and timers, and is not bound to another
  game.
- **From NFSU2-R36S** we take the R36S-specific parts, which can be separated from its runtime: `d3d9_gles` with
  MojoShader (graphics backend under our D3D8 layer), glibc compatibility, gamepad handling, build and packaging
  scripts, memory tricks and PGO. DirectInput 8 as a reference.
- **Ours**: native CRT, D3D8 → D3D9 layer, DirectInput 8, ACM, 3D sound.

Main risk: `win32hle` keeps evolving in pcrecomp. We pin it at `ef3f0da` and update only when needed, rerunning
the selftests.

Later decisions (see `docs/NOTES.md`): Direct3D 8 got its own GLES2 renderer in C (`src/d3d8/d3d8_gl.c`) instead
of going through `d3d9_gles`; the game turned out not to use DirectSound's 3D sound.
