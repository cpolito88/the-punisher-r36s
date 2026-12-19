# Work log

## 2026-11-02

- Phase 0 started. Git repo initialized (branch `main`), `.gitignore` for `work/`, `gen/`, exe/DLL/movies and `.venv/`.
- Development host: Linux (WSL2) with Docker. Not a concern for ArkOS compatibility: the aarch64 build happens in
  the Ubuntu 22.04 Docker container (glibc 2.35), as in NFSU2-R36S. The host is only for Python tooling and
  debugging.
- Python tooling as a **uv** project (`pyproject.toml`, `uv.lock`, `uv sync`, `uv run`): `pefile 2024.8.26`,
  `capstone 5.0.7`. Test: capstone correctly disassembles an x86-32 prologue.
- Game exe: `pun.exe`; `punisher.exe` is the MFC launcher (Play/Setup/Update), not needed by the port.
- Wrote `scripts/recon.py` (identity, sections and entropy, Rich header, imports by subsystem, strings, DLLs).
  Tested on a test MSVC x86-32 PE, then on `pun.exe`. Output in `work/recon_*.md` (not in the repo).
- **Phase 1, main results** (details in `docs/BINARY_REPORT.md`):
  - The game is **Direct3D 8**, not 9 as the plan assumed: NFSU2's `d3d9_gles` layer is not enough, a
    D3D8 layer is needed. Plan updated.
  - MSVC 7.1, no relocations, static Havok, Bink 1.6c, DirectSound 8 through COM + ACM, no `CreateThread`.
  - The retail v1.00 exe (3 CDs, InstallShield installer, English) is protected by **SecuROM**.
- **Decision (user)**: only the port's files are distributed; everyone copies the files from their own copy of the
  game and generates the aarch64 binary from their own exe. Phase 1 → **go**.
- No official PC patch found online (only a 1.10 patch for the demo).
- Reference repos cloned into `../refs/` (pcrecomp, nfsu2-recompiled, nfsu2-recompiled-r36s, nfsc-sw).
  pcrecomp's commit `35548b8` is there; HEAD is 164 commits ahead.
- **Finding**: pcrecomp HEAD contains `runtime/win32hle/`, a Win32 implemented on SDL2/POSIX to run lifted code off
  Windows (arm64 too), with `dsound.c` (SDL2), `bink.c` (ffmpeg), `winmm.c` (`timeSetEvent` on threads),
  `ole32.c`, user32/gdi32, DirectX 6 DirectDraw and Direct3D (software rasterizer). There is no D3D8,
  DirectInput, ACM or DirectSound 3D. It is an alternative to the NFSU2 shims, but the R36S patches `0001`-`0014`
  are meant for `35548b8`: to evaluate (decision to take with the user).
- `nfsc-sw/xboxrecomp/src/d3d/` contains a D3D8 (Xbox) → OpenGL layer (`d3d8_gl.c`, `d3d8_device.c`,
  `d3d8_vsh.h`): a possible reference for the D3D8 layer. `xboxrecomp` is MIT-licensed (sp00nz), so reusable.
- Docker: for public images an empty temporary `DOCKER_CONFIG` avoids the user's credential helper.
- Retail installer (`data1.hdr`, `data1`-`data4.cab`) extracted to `work/retail/` with `unshield` (Ubuntu 22.04
  container). Added `pycdlib` to the uv project to read the CDs (bsdtar cannot read disc 1).
- **Key result**: in the retail exe the game's code is plain except for a 20 KB encrypted block
  (`0x5db000`-`0x5dffff`, CRT startup and about 42 functions) and about 200 API calls redirected by SecuROM.
  So the port can be built from the retail exe (details in `docs/BINARY_REPORT.md`, section 11).
- **Decision (user)**: the build accepts **only the original retail exe** (SHA-1 `357f8e68…`), rebuilding the
  redirected imports and replacing the encrypted block.
- **Test of the R36S patches `0001`-`0014` on pcrecomp** (temporary copy, `../refs/` untouched):
  - on `35548b8`: all 14 apply with `git am` (control);
  - on HEAD (`ef3f0da`, 164 commits later): applying the series as commits and merging it with `git merge-tree`,
    the conflicts are **15 hunks in 4 files**: `native32/native32.c` (7), `recomp32/recomp_types.h` (3),
    `tools/lift/difftest.py` (3), `tools/lift/lift32.py` (2). Almost all a few lines long; the largest is in
    `difftest.py` (46 lines on the R36S side). The rest of the series (+1032/-36 lines) merges without textual
    conflicts.
  - Non-textual risk: HEAD has its own SSE implementation (`feat/lift32-sse`, "packed integer SSE2 on xmm") that
    may overlap the SIMD emitter of patch `0002` (`simd32.py`). To check by hand.
  - `native32` is the runtime that runs only on Windows: its 7 conflicts matter only with the Windows host.
- Chose the **pcrecomp `35548b8` + R36S patches** base (user). Phase 2 environment:
  - `docker/Dockerfile.build` (from the R36S repo, MIT, + `unshield`), `punisher-build` image built;
  - `patches/pcrecomp/` (14 R36S patches, MIT), `scripts/setup_pcrecomp.sh` → `work/pcrecomp` (`547784a`);
  - `THIRD_PARTY.md` with the attributions.
  - Started the full pipeline `python3 -m tools pun.exe --all` in the container as an environment test
    (log in `work/liftest/translator.log`).
- `config/securom_imports.txt`: **229 sites**, all `call [IAT]` (6 bytes), with the
  address and the import's name. Every differing byte outside the encrypted block is covered. The original import
  directory (RVA `0x21c480`, size `0xdc`) is still intact in `.rdata`, in the retail exe too.
- Encrypted block `0x5db000`-`0x5dffff`: it holds **only MSVC 7.1 CRT** (CRT SEH filters and handlers, `_unlock`,
  printf's `_output` straddling the edge, x87 routines like `fmod`/FPU control, startup). No game code found. To
  do: a "VA → CRT function" table for the entry points used from outside, with native implementations in the
  runtime (like NFSU2's CRT overrides). The exact boundaries will come from the catalog.
- **Phase 2 exit criterion met** (as an environment test):
  `python3 -m tools pun.exe --all` in the container: **11,518 functions** lifted in 4 min 40 s (10,421 from
  discovery, 465 C++ EH stubs/funclets, 972 aliases), 12 C files totalling about 273 MB. No unhandled-instruction
  markers. `-fsyntax-only` with `aarch64-linux-gnu-gcc` (GCC 11) passes on every file; `-O2 -mcpu=cortex-a35`
  builds tried on `recomp_0011.c` (518 functions, 5 s) and `recomp_0000.c` (1000 functions, 121 s): both without
  errors. The largest file (`recomp_0004.c`, 62 MB) will need a finer split, as in NFSU2.
- `scripts/prepare_exe.py`: from the **retail** exe it creates `work/punisher.analysis.exe` (SHA-1 `019ca50b…`):
  original import directory restored, 229 sites rewritten as `call [slot]` with the slot found from the import's
  name, encrypted block filled with `int3`, SecuROM sections non-executable, original entry point.
  Any exe other than the retail one is rejected.
- `scripts/run_lift.py` (from NFSU2-R36S, MIT, adapted) and `scripts/lift.sh` (seeds, catalog, lifting).
  Lifting accepts only the analysis copy.
- First catalog comparison: 119 more seeds in the analysis copy, coming from pointers to game code inside `.vdms`
  (SecuROM data). `prepare_exe.py` now **zeroes** the SecuROM sections; new SHA-1 of the analysis copy
  `70846617…` (updated in `run_lift.py`).
- **Lifting from the retail exe** (analysis copy): 1,684 seeds, **11,224 functions**, 0 failures, 98 excluded
  (encrypted block). What is missing comes from the encrypted block:
  - 20 functions have parts inside the block (jumps or tails that end there);
  - 53 functions are CRT reachable only from the block (plus `0x5e79c0`, called from the
    block and from the tail of `_output` at `0x5e006b`-`0x5e0098`, which must be replaced together with `_output`);
  - 1 function (`0x5e0008`) is an artefact at the block's edge.
  Conclusion: the retail exe, with the import table and the block replacement, gives the whole game code.
- **89 entry points** in the block used from outside. All recognizable MSVC 7.1 CRT, for example:
  `_SEH_prolog`/`_SEH_epilog` (`0x5de55c`/`0x5de597`), `_getptd` (`0x5def81`), `_errno` (`0x5dd43a`),
  `__doserrno` (`0x5dd443`), `isdigit`/`isspace` (`0x5dccb4`/`0x5dccee`), `malloc`/`free`/`calloc`
  (`0x5dbc0b`/`0x5dbaf3`/`0x5dd88f`), `qsort` (`0x5db530`), `strchr` (`0x5db800`), `_chkstk` (`0x5dbcb0`),
  `_fsopen` (`0x5db187`), `setjmp` (`0x5dcb30`, `VC20` signature), `sprintf` (`0x5dd819`) and `_output` (starts at
  `0x5df88c`, tail up to `0x5e00xx`), `exit`/`_exit` (`0x5dc45b`/`0x5dc46c`), `terminate` (`0x5df228`),
  `__InternalCxxFrameHandler` (`0x5deeb9`). Identifications to confirm one by one (raw list in
  `work/block_entries.txt`). Next step: `config/overrides.txt` with these entries and native implementations.
- CRT startup (`WinMainCRTStartup`, `0x5dd508`, in the block): standard MSVC 7.1 sequence. Outside the block:
  `_heap_init` `0x5e16ef`, `_RTC_Initialize` `0x5e3cbf`, `_ioinit` `0x5e3ac1`, `__crtGetEnvironmentStringsA`
  `0x5e5ec6`, `_setargv` `0x5e5e24`, `_setenvp` `0x5e5bf1`, `_wincmdln` `0x5e5b94`, `_XcptFilter` `0x5e5a30`.
  In the block: `_mtinit` `0x5df139`, `_cinit` `0x5dc32e`, `exit` `0x5dc45b`, `_cexit` `0x5dc47d`,
  `_amsg_exit` `0x5dd4bf`, `fast_error_exit` `0x5dd4e4`. **WinMain = `0x4de940`** (identification to confirm):
  reachable only from the startup, so missing from the retail catalog → it must be added as a seed.
- Closure of the block functions needed: **136 functions, about 17.5 KB**, i.e. almost the whole block (also
  `_output` 2 KB, the C++ EH handler, `qsort`, number conversions).
- **The game throws no C++ exceptions**: no `_CxxThrowException` in the exe; the only `RaiseException` is in
  `_raise_exc` (`0x5e3e88`, CRT math errors). The EH funclets never run under normal conditions.
- Game/CRT boundary: the CRT takes about `0x5da400`-`0x5e9xxx`; after it come the game's EH funclets and dynamic
  initializers (e.g. `0x5ea600`+ calling destructors). "Game → CRT" entry points: **about 80-85**.
- **Decision (user)**: **native** CRT. The CRT functions the game calls are replaced by native implementations;
  the encrypted block stops being a problem. Details and constraints in `docs/CRT.md`.
- CRT in the exe: `0x5da314` (`_cfltcvt_init`) - about `0x5e9f60`; then `msacm32` thunks, game functions and from
  `0x5ea600` EH funclets and initializers. C++ initializers `__xc` `0x61e000`-`0x61e7b4` (493 entries), C `__xi`
  `0x61e7b8`-`0x61e7d0` (from `_cinit`, `0x5dc32e`).
- Identified all **82 entry points** game → CRT (plus `_purecall` from 79 vtables): `config/crt_native.txt`
  (69 CRT functions; 13 `msacm32` thunks and 3 game functions stay lifted). Methods: reading the
  disassembly; math told apart by the x87 instructions used (`fsqrt`+`fpatan` with/without `fxch` =
  `acos`/`asin`; `ceil`/`floor` from the FPU control word passed to `_ctrlfp`, `0x1b3f` = up, `0x173f` = down).
  Two names remain guesses (`_CIpow?`, `__report_gsfailure?`).
- Findings: `longjmp`/`_setjmp3` are used (13 and 4 callers); the standard C++ library is linked into the game
  code and uses stdio internals (`_lock_file`, `_fseek_nolock`, `_flsbuf`, `_output`, `_getptd`), so the native
  stdio must keep the `FILE`s in guest memory with the MSVC layout.
- `config/seeds.txt` (WinMain `0x4de940`) read by `scripts/lift.sh`; `run_lift.py` uses `config/crt_native.txt`
  as overrides.
- Lifting with CRT overrides and seeds (`lift.sh` also uses `config/crt_native.txt` as seeds): **11,229
  functions, 0 failures, 69/69 CRT overrides, WinMain present**, no direct calls to
  undefined functions. The 47 excluded functions of the encrypted block are not called by the game code. 16
  `int 6` remain in internal CRT routines (`0x5e27ba`-`0x5e29f5`), not reached by the game.

## 2026-11-03

- Runtime comparison (details in `docs/RUNTIME.md`):
  - NFSU2-R36S's real runtime is `android/app/src/main/cpp/guest_runtime.cpp` + 15 `.inc` files (about 12,000
    lines), bound to NFSU2 (199 references to SPEED2.EXE symbols/addresses); `src/runtime` holds only
    game-specific hooks;
  - pcrecomp HEAD's `win32hle` (`ef3f0da`) builds against our `recomp32` headers (35548b8 + patches) with
    **a single incompatibility** (`xmm_t` vs `V128`), solved by a 2-line header: with it **12/12 selftests pass**
    in 64-bit based mode (Ubuntu 22.04 container + SDL2).
  - Recommendation: hybrid with `win32hle` as the base, R36S parts from NFSU2 (`d3d9_gles`, glibc compat, gamepad,
    packaging), our own native CRT, D3D8, DirectInput 8, ACM, 3D sound. Waiting for the user's decision.
- **Decision (user)**: hybrid runtime with `win32hle` as the base. Phase 4 started:
  - `src/win32hle/`: copy of pcrecomp `ef3f0da` with two changes (`recomp_lookup_manual` weak in `host_lite.c`;
    `compat_35548b8.h`), documented in `src/win32hle/VENDORED.md`;
  - `src/crt/`: CRT override registry (`crt_native.c`, table generated by `scripts/gen_crt_table.py` from
    `config/crt_native.txt`; functions not written yet stop and say their name) and native startup
    (`crt_start.c`: the game's `__xc` initializers skipping the CRT's, then WinMain);
  - `src/host/main.c`: desktop host (permissive win32hle boot: missing imports name themselves when called);
  - `scripts/build_host.sh` (in the container; image updated with native gcc and SDL2): lifted code at `-O1`,
    runtime, link into `build/host/punisher` (`/build/` ignored by git).
- **M1/M2 reached (x86-64 desktop host)**: `scripts/build_host.sh` builds the 31 lifted code files (`-O1`,
  4 jobs, about 10 minutes the first time), win32hle, CRT and host; link succeeded, `build/host/punisher` 86 MB.
  The only missing symbol at the first link: `__rdtsc` (lifted `rdtsc` instruction), provided in
  `src/host/rt_support.c` as a monotonic counter in ns.
- First run (`SDL_VIDEODRIVER=dummy`, in the container): exe mapped at `0x400000`, **161 imports bound**, native
  startup under way; it stops at the first static C++ constructor on **`atexit`** (first CRT function not yet
  implemented), as expected. Next: implement the native CRT following the stops (M3-M5).
- **Native CRT: 69/69 functions** (`src/crt/`: `crt_helpers.c` compiler helpers with effects identical to the
  original on stack/registers/x87, `crt_proc.c` memory/atexit/exit/_getptd/rand/qsort, `crt_string.c`,
  `crt_stdio.c` with `FILE`s in guest memory in the MSVC layout, printf family through `hle_guest_format`,
  `_findfirst` on top of win32hle's FindFirstFileA, `crt_math.c`). `_setjmp3`/`longjmp` stop with a message.
- **M5 reached**: 491 C++ initializers run (1 of the CRT skipped), **WinMain is entered** and goes on: it creates
  `HKCU\Software\THQ\The Punisher\version`, reads `dvd_pc\data\legals.vpp` and `tables.vpp`, reads
  `Resolution Width/Height`, `Soundcard`, `Lowres Textures` from the registry (missing: the launcher writes them),
  then stops on **`Direct3DCreate8`** (called from `0x5a3150`).
- Test environment: `work/gamedir/` with `pun.exe` (analysis copy) and `dvd_pc` → `/game/dvd_pc`, mounting
  the game installation (`GAME_DIR`) on `/game` in the container. Useful variables: `HLE_REGTRACE`, `HLE_FILETRACE`,
  `HLE_MSGTRACE`, `PUNISHER_FILETRACE`.
- Docker: without systemd the daemon must be restarted by hand after every WSL restart.
- **Null D3D8 layer** (`src/d3d8/`): method tables generated by `scripts/gen_d3d8_methods.py` (`d3d8_methods.h`,
  X-macros with index and argument count for every interface); every method has a weak default that logs the
  first call and answers `D3D_OK`; implemented `Direct3DCreate8`, `IDirect3D8` (adapter, modes, caps with
  hardware T&L, VS/PS 1.1), device state and resources (2D/cube/volume textures, surfaces, VB/IB with Lock/Unlock
  in guest memory). No drawing: it is there to let the game proceed.
- **Missing imports covered** (`src/shims/`): `DirectInput8Create` with keyboard and mouse and no input, 13 ACM
  functions without a codec, 4 Bink functions, 5 user32 functions.
- **Bug found**: `hle_com_vtable` resolves methods by global name, so `IDirect3D8::GetDeviceCaps` ended up on
  GDI's `GetDeviceCaps` and the game rejected the card ("requires Direct3D T&L vertex processing"). Method names
  now carry the interface prefix (`IDirect3D8::GetDeviceCaps`).
- **Status**: the game creates the device (640x480, fullscreen, `HARDWARE_VERTEXPROCESSING`, no `FPU_PRESERVE`)
  and the first textures (640x480 render target, 256x256), then hangs without messages. Next: find out whether it
  is waiting or looping.
- `scripts/run_host.sh`: the `timeout` now runs inside the container (with `--init`); outside it killed only the
  docker client and the game kept running.
- **Watchdog** (`src/host/watchdog.c`, linked with `-rdynamic`): with `PUNISHER_WATCHDOG=N`, after N seconds it
  prints 3 samples of the native stack (`sub_XXXXXXXX` functions) 1 s apart and exits (code 75).
- **Hang after the textures solved**: the game was paused in `sub_00510D50` (`Sleep(1000)` + message queue)
  because the "application active" flag `0xbc5944` stayed 0. The WndProc `0x524d40` sets it on `WM_ACTIVATE` /
  `WM_ACTIVATEAPP` (`0xbc5945` = quit, set on WM_CLOSE/WM_DESTROY). win32hle created the `WS_VISIBLE` window
  already active but without sending those messages: fixed in `src/win32hle/user32.c` (change 3 in
  `VENDORED.md`).
- **M6-M8 reached (with the null device)**: window, D3D8 device, **first `Present`** and a stable main loop
  (about 15,000 frames in 40 s without drawing). The game opens `misc`, `misc_pc`, `music`, `audio`, `voice`,
  `thp_guns`, `shaders` (10 shaders), `mini.vpp`; DirectSound8 (`CLSID {3901CC3F-...}`) not available and Bink
  movies skipped. No unimplemented D3D8 method reported. Probably stuck on a start screen/menu waiting for input:
  to find out something must be visible → next step real rendering (or at least frame dumps).
- **D3D8 usage report** (`PUNISHER_D3DUSAGE=N`: at frame N it prints calls per method and the state combinations
  at draws, then exits). On the screen where it stops now: 3 draws per frame, all `DrawPrimitive` triangle strips
  with FVF `0x244` (XYZRHW + diffuse + 2 texcoords), fixed-function only (stage 0 modulate, stage 1 disabled), no
  lighting; two quads on a 640x480 render target and one on the back buffer, plus a surface `LockRect` per frame.
  At load: 1,560 textures (1,177 32x32 A8R8G8B8, most of the rest DXT5/DXT3), 48 VBs, 44 IBs, 3 vertex shaders and
  7 pixel shaders created.
- **Decision (user): our own GLES2 renderer in C** on top of the D3D8 state already kept in guest memory, instead
  of D3D8 → `d3d9_gles`. Reason: `d3d9_gles` depends on the DXVK headers and on the NFSU2 bridge (DXT decoding,
  render thread) and its fixed-function pipeline has no lighting. Pieces are taken from `d3d9_gles` (fixed-function
  GLSL generator, MojoShader for vs/ps 1.1, GL state cache) with MIT attribution.
- **GLES2 renderer** (`src/d3d8/d3d8_gl.c`): surfaceless EGL context (Mesa llvmpipe) in the container, SDL GLES2
  window with a display; every render target (back buffer included) is a texture with an FBO and drawing is upside
  down (D3D row 0 = GL row 0), at Present the back buffer goes to the screen the right way up in 4:3.
  Fixed-function: XYZRHW/transformed vertex shader, pixel shader generated from the stages (cached per
  combination), alpha test in the shader; textures converted to RGBA8 (DXT1-5 decompressed on the CPU);
  vertices/indices read from guest memory; `LockRect` of a render target reads back from the GPU. Diagnostics:
  `PUNISHER_SHOT=f1,f2` (PNG of the back buffer), `PUNISHER_GLDEBUG`, `PUNISHER_NOGL`. Missing: lighting, fog,
  texture transforms, vs/ps 1.1 shaders (MojoShader).
- Renderer problems solved: (1) the game draws the loading screen from a `timeSetEvent` callback, which win32hle
  runs on a thread of its own → the GL context moves to the thread that enters the renderer and is released when
  that thread gives up the machine (`hle_release_hook`, change 5 in `VENDORED.md`); (2) the game sets
  `MIPFILTER` on single-level textures: in GLES an incomplete mipmapped texture samples black → mipmap filtering
  only with a complete chain.
- `HLE_BINK_SKIP=1` (change 4 in `VENDORED.md`): without a decoder Bink movies last as long as the original but
  black; with the variable they last 2 frames.
- **First real frames**: loading screen (tip, LOADING bar, skull) and the **PROFILES** menu with the first-run
  "PROFILE NAME: PUNISHER_" window, waiting for Enter. Next: input (keyboard from SDL to DirectInput 8 and window
  messages), then audio.

### 2026-11-03 — input, menus and the first mission

- **Input** (`src/host/input.c`): SDL events become DirectInput 8 state and buffered queues (DIK codes) and
  window messages (win32hle's `hle_input_key`/`hle_input_mouse`; `TranslateMessage` derives `WM_CHAR`). Events
  are read on the window's thread, from `PeekMessage` (win32hle pump hook) and from Present. The game uses
  DirectInput **only for the mouse** (`DIMOUSESTATE2`, 256-entry buffer, `SetCooperativeLevel` 0x5 =
  exclusive+foreground); the keyboard goes through window messages. `PUNISHER_INPUT="frame:Key[+duration],..."`
  simulates keys (SDL names), `PUNISHER_DITRACE=1` traces DirectInput, `PUNISHER_HLETRACE=from-to` traces shim
  calls in those frames.
- **Briefing ignoring Enter/Esc**: the preview `movies\brief\bf_nycrk.bik` loops by reopening at the end of the
  movie; with `HLE_BINK_SKIP=1` (2 frames) it reopened every 3 frames and the menu never accepted confirm/back.
  `HLE_BINK_SKIP=N` now cuts movies to N frames: **use `HLE_BINK_SKIP=30`**.
- Profiles are saved in `work/gamedir/profiles/*.pun`: delete them to start again from the first run.
- **Lifting bug: thunks to the CRT in the encrypted block.** Game functions like `0x559A20: jmp strrchr` were
  merged by the catalog with the target's body, which is `int3` in the analysis copy: the lifted code returned
  without running the function and without popping the return address, and the caller lost 4 bytes of stack
  (crash at mission start, `this` = 0x2F). `run_lift.py` now removes the blocks reached only by jumping into an
  override or into the encrypted block (82 blocks): the jump becomes `RECOMP_ITAIL` to the native override. Thunks
  like this: `strncpy` (84 callers), `strchr`, `strrchr`, `fseek`, `_vsnprintf`, plus four new native overrides
  (`strncmp`, `_strdate`, `_aligned_malloc`, `_aligned_free`): native CRT 73/73.
- Crashes: an always-on handler (`watchdog.c`) for SIGSEGV/SIGBUS/SIGFPE/SIGILL/SIGABRT with the address (also as
  a guest VA), guest registers, last lifted function, last 12 indirect calls and native stack. gdb added to the
  Docker image.
- **First mission**: profile → difficulty → apartment → War Zone (map) → briefing → START MISSION → in-engine
  interrogation cutscene → alley with the tutorial "USE W, A, S, D TO MOVE AROUND". Reproducible sequence:
  `scripts/run_host.sh 400 HLE_BINK_SKIP=30 PUNISHER_INPUT=1600:Return,2000:Return,2600:Return,3200:Return,3800:Return`.
  Visible defects: white spiky triangles on the characters (vertex blending/skinning not handled), a white box in
  place of the movies in the menus; `IDirect3DDevice8::GetLight` not implemented. ~35 fps in llvmpipe.

### 2026-11-03 — character skinning and fixed-function lighting

- In-game usage report (`PUNISHER_D3DUSAGE=7000`): characters are **fixed-function vertex blending**, not
  shaders: FVF `0x11A` (XYZB3 + normal + 1 texcoord), `VERTEXBLEND=3` (4 matrices `WORLD`..`WORLD3`, the last
  weight is 1 − sum), `LIGHTING=1`, `COLORVERTEX=0`; tiny draws (~3.5 triangles, ~2,000 per frame) with the
  matrices changed for every bone group. Also `0x112` objects (normal, lit). No vertex shader in the draws.
- Renderer: vertex shader generated per key with blending of up to 4 `WORLD(i)·VIEW` matrices (weights from the
  `a_weight` attribute, normals blended the same way) and **D3D8 lighting** in camera space: directional, point
  and spot lights (range, attenuation, falloff), global ambient `D3DRS_AMBIENT`, specular with `LOCALVIEWER`,
  material sources (`COLORVERTEX` + `*MATERIALSOURCE`), `NORMALIZENORMALS`. At most 8 active lights (`u_light`
  uniform, 7 vec4 per light). `INDEXEDVERTEXBLENDENABLE` not handled (reported if used; the game does not use it).
- D3D8: `SetLight`/`GetLight`/`LightEnable`/`GetLightEnable` with a table by index and D3D's default light;
  default values of `COLORVERTEX`, `LOCALVIEWER`, `DIFFUSE`/`SPECULARMATERIALSOURCE`.
- Result: interrogation cutscene and alley with whole, lit characters (before, white spiky triangles). In
  llvmpipe gameplay slows down (~21 fps versus ~35): to watch on the Mali (per-vertex lights).

### 2026-11-13 — audio: DirectSound 8 and the MS-ADPCM codec

- Format: all sounds are **Microsoft ADPCM** (`WAVE_FORMAT_ADPCM`, 4 bits) inside the `.vpp`s: mono 22050 Hz
  effects and voices (`audio.vpp`, `voice.vpp`), stereo 44100 Hz music (`music.vpp`). The game converts them to
  16-bit PCM with ACM (`acmStreamConvert`) before writing them into DirectSound buffers.
- `msacm32.dll` is **delay-loaded** (`LoadLibraryA` + `GetProcAddress`): win32hle did not know it as a system
  DLL and ACM was never called. Added to the list in `module.c` (change 7 in `VENDORED.md`).
- `src/shims/msacm32.c`: an "MS-ADPCM" driver (enumeration, details, metrics) with a native decoder; streams
  convert whole blocks (the last partial block too with `ACM_STREAMCONVERTF_END`), plus the PCM -> PCM copy.
  `PUNISHER_ACMTRACE=1` prints the calls.
- `dsound.c` (win32hle, change 6): `CoCreateInstance(CLSID_DirectSound8)` and the extra methods of `IDirectSound8`
  and `IDirectSoundBuffer8`. **No DirectSound 3D sound**: the initialization (`sub_00537B50`, called with the 3D
  argument fixed at 0) creates the primary buffer without `DSBCAPS_CTRL3D`, and the game positions its sounds
  itself with volume and pan ("Sound3DPlayer2D"). The I3DL2 reverb (`SetFX`) is not used.
- `Soundcard` registry value: if it is `"No Sound"` the game turns audio off; missing = audio on.
- Checking without a sound card: `SDL_AUDIODRIVER=disk scripts/run_host.sh 150 SDL_DISKAUDIOFILE=/src/work/gamedir/sdlaudio.raw
  ...` writes the mixer output (s16 stereo 44100 Hz). Music in the menus, voices in the cutscenes, sounds in
  gameplay; cutscenes now last as long as their lines (the alley comes around frame 12000 instead of 8000).
- Bink movies are still silent (`bink.c` without a decoder).

### 2026-11-13 — Bink movies with ffmpeg, sound timer deadlock

- Movies: 80 Bink 1 files (`BIKi`), 640x480 at 29.97/30 fps (cinematics, with audio) and 320x240 (menu previews,
  no audio). The game uses `BinkCopyToBufferRect` (D3D A8R8G8B8 texture = `BINKSURFACE32`), `BinkSetVolume@12`,
  `BinkSetSoundTrack`, `BinkSetMemory`; no `Goto`/`Pause`: looping previews reopen at the end of the movie.
- `scripts/setup_ffmpeg.sh [host|aarch64]`: minimal static ffmpeg 6.1.2 (`bink` demuxer, `bink` and
  `binkaudio_*` decoders, swresample; ~11 MB of `.a`) in `work/ffmpeg/<target>`, tarball checked against its
  SHA-256 (signature verified with the FFmpeg release key). `build_host.sh` uses it if present
  (`-DHLE_WITH_FFMPEG`), otherwise movies are skipped as before. The Docker image has no `xz`: the archive is
  extracted with Python.
- `bink.c` (change 8): win32hle's ffmpeg variant with the Bink 1.6 functions it lacked. Result: opening movies
  (Marvel, Volition, the 3112-frame story) with audio, an animated mission preview in the briefing instead of the
  white box. Without `HLE_BINK_SKIP` the profiles menu comes around frame 5000.
- **Deadlock** (change 9, `winmm.c`): on entering the briefing the game calls `timeKillEvent` on the sound timer
  (`sub_00539780`, every 250 ms, `TIME_PERIODIC`) while holding the sound system's critical section, which the
  callback was entering; win32hle always waited for the callback to end → no sound forever and sometimes a stuck
  game. Now it waits only with `TIME_KILL_SYNCHRONOUS`. Found with gdb in the container (`--cap-add SYS_PTRACE`,
  `docker exec -u 0 ... gdb -p PID -batch -ex "thread apply all bt"`).

### 2026-11-13 — repository in English

- Code, comments, program messages, documentation and commit messages translated into English (user request);
  from now on everything in the repo is written in English.

### 2026-11-13 — fixed-function fog

- The usage report now also records `FOGTABLEMODE`, `FOGVERTEXMODE`, `RANGEFOGENABLE` and the distinct fog
  parameters (color, start, end, density) seen at draws with `FOGENABLE`.
- Up to the alley (frame 12600: menus, movies, interrogation cutscene, first mission) **no draw has fog**. In the
  code, `sub_005181xx` enables `FOGENABLE` only when a per-level float (`[0x759df4]`) is greater than the constant at
  `0x616704`; elsewhere the game sets `FOGTABLEMODE` = EXP (`0x516F70`), `FOGCOLOR` and `FOGDENSITY`, never
  `FOGVERTEXMODE`. So fog belongs to other levels, as per-pixel exponential fog.
- Renderer (`d3d8_gl.c`): D3D8 fog as a key of the fixed-function program: table fog per pixel (the vertex shader
  passes the depth: `w` for XYZRHW vertices, eye-space z otherwise), vertex fog per vertex for transformed vertices
  (eye z or, with `RANGEFOGENABLE`, the real distance), otherwise the vertex's specular alpha; LINEAR, EXP and
  EXP2; `color = mix(FOGCOLOR, color, f)` before output, alpha untouched. A missing specular attribute now
  defaults to alpha 1 (no fog).
- Check: a temporary build forcing EXP fog (density 0.004, grey) on the interrogation cutscene and the street gives
  fog growing with distance (near characters clear, far street grey). The real values will be checked on a level
  that has fog.

### 2026-11-13 — first R36S build

- Test device: R36S **clone** (board `G80CA-MB V1.3-20251212`, panel 8) with **dArkOS RE**: Rockchip BSP kernel
  4.4.189 (so the proprietary Mali driver), glibc **2.41** (Debian 13 base, read from the initramfs on the SD's
  BOOT partition). Builds made in the Ubuntu 22.04 container need at most glibc 2.35, so they run there as they
  are. ArkOS (older glibc) will need NFSU2-style compatibility for a public package.
- `wsl --mount` does not attach the SD in a USB card reader (`0x8007000f`); the FAT32 BOOT partition was read
  through a drive letter given in Disk Management and `mount -t drvfs`.
- Image: an **arm64 sysroot** in `/opt/sysroot-arm64` (SDL2, SDL2_ttf, EGL, GLES2, zlib extracted from Ubuntu's
  arm64 packages, not installed). `TARGET=r36s scripts/build_host.sh` (`scripts/build_r36s.sh`):
  `aarch64-linux-gnu-gcc -O2 -mcpu=cortex-a35`, linked against the sonames the device provides
  (`libSDL2-2.0.so.0`, `libSDL2_ttf-2.0.so.0`, `libEGL.so.1`, `libGLESv2.so.2`, `libz.so.1`) → `build/r36s/punisher`
  (87 MB, highest symbol version `GLIBC_2.35`). First full build 24 minutes with 4 jobs, almost all of it in the two
  largest lifted files (58 and 46 MB: 10 and 14 minutes). `scripts/setup_ffmpeg.sh aarch64` builds ffmpeg too.
- Renderer: fullscreen at the display's size under SDL's KMSDRM driver (or with `PUNISHER_FULLSCREEN`).
- `ports/r36s/`: PortMaster-style launcher `The Punisher.sh` (sources PortMaster's `control.txt` if present, starts
  `gptokeyb` with `punisher.gptk`, the mapping described further down; log in `ports/punisher/log.txt`). `scripts/stage_r36s.sh` puts the binary (stripped), `pun.exe`, the mapping
  and a fallback `libSDL2_ttf` into `work/r36s/ports/`; `dvd_pc/` is copied by hand from the installation.
- Not run on the device yet.

### 2026-11-13 — first runs on the R36S, performance

- It runs: Bink movies with sound, menus, profile, briefing, first mission. Far from playable, though.
- First run: well under 1 fps in game. The renderer released its GL context at every `hle_yield` (every import
  while another thread waits for the machine): on a tiler like the Mali a release flushes the partial frame. The
  context now goes only at real waits, or at a yield when another thread asked for it (`g_gl_want`); `hle_release_hook`
  gets a `yielding` argument (change 10 in `VENDORED.md`).
- Log line every 300 frames: fps, draws per frame, and per frame the time in draws (and in the GL draw calls
  themselves), present, texture uploads, context releases, render target readbacks, shader compiles.
- Second run (dArkOS RE, governors at `performance`):
  - menus **30 fps** (248 draws/frame, 9 ms of drawing);
  - intro movies 5-8 fps;
  - first mission **2.5 fps**: ~4,400 draws/frame on average (up to 9,900), **~190 ms/frame in draws** (~43 µs
    per draw: tiny skinned draws with client-side arrays), ~200 ms/frame elsewhere (not measured yet);
  - 18 shaders compiled at mission start in **5 s** (~280 ms each on the Mali);
  - one 640x480 render target readback (`LockRect` of the back buffer) every frame, from the main loop (guest
    `0x510D50`): it makes the CPU wait for the GPU.
- `src/host/prof.c`: sampling profiler (`PUNISHER_PROF=<frames>`, on in the launcher): a thread samples the render
  thread every 1 ms (lifted function, import, or waiting for the machine) and logs the busiest buckets. No signals:
  they would cut the game's `Sleep`s short.
- Usage statistics of `d3d8.c` (state combinations at draws) only with `PUNISHER_D3DUSAGE`: before, every draw
  searched the table.
- `punisher.gptk`: on these pads gptokeyb sees shoulders and triggers swapped (noted in another port's mapping): R2
  shoots, L2 aims; right stick slowed down (`mouse_scale = 2048`, it turned far too fast).
- Next: the profile of the "elsewhere" half; then batching of the tiny draws and vertex buffers on the GPU, an
  on-disk shader cache, and the per-frame readback.
- Third run, with the profiler: `mmioOpenA` took 46-57% of the time. win32hle read the whole file at open, and The
  Punisher opens its **455 MB `music.vpp`** with `mmioOpenA` at every music change (tens of seconds from the SD,
  half the RAM). The file is now **mapped** (`mmap` over a `hle_vm_reserve` range, private): only the touched
  pages are read (`winmm.c`, part of change 10).
- The per-frame readback: the main loop (`0x510D50`) locks the back buffer `D3DLOCK_READONLY` and unlocks it at
  once without reading (a CPU/GPU sync). That lock no longer reads the GPU back (15-30 ms per frame on the R36S).
- Profiler fix: the "inside an import" flag is per thread (a thread blocked inside an import made the main
  thread's lifted code count as that import).
- Fourth run: menus **60 fps**, mission loading down from ~2.5 minutes to tens of seconds (mostly shader compiles,
  18 in 3.4 s). In the mission **3.3 fps**, ~300 ms a frame: draws 212 ms for ~5,000 draws (107 ms in the GL draw
  calls themselves, the rest our code and GL state calls), lifted code ~67 ms spread over many functions, present
  22 ms. Next: batching the tiny draws.
- `punisher.gptk`: gptokeyb's `mouse_scale` is a divisor (checked in its code: stick value past the deadzone /
  `mouse_scale`, every `mouse_delay` ms); now 4096 and 32 ms.

### 2026-11-13 — batching of the tiny draws, device diagnostics

- **Batching** (`d3d8_gl.c`): consecutive triangle draws (lists, strips, fans) with the same state, i.e. everything
  the renderer reads from the device except the WORLD matrices (`bsig`: render and stage states, textures and their
  versions, viewport, material, lights, VIEW, PROJECTION, targets, FVF), are joined: their vertices are blended and
  moved to camera space on the CPU into one array and drawn with one call, with the batch's own copy of the state.
  The batch is drawn when the state changes, at Clear, Present, a readback, a texture lock or copy, before a
  resource is freed, or when full (65,535 vertices). `PUNISHER_NOBATCH=1` turns it off.
- Desktop: the alley goes from 6,516 draws to 396 GL draws a frame, the cutscenes from 3,000-5,900 to 100-170;
  images identical (menus with and without batching, characters in close-up checked).
- Device (fifth and sixth runs): mission **6 fps**, then **7-10 fps** with the runtime built `-O2
  -mcpu=cortex-a35` (it was `-O1`). Now the GL draw calls cost 10-15 ms a frame and our own work per draw
  (signature, blending on the CPU) ~18 µs on the Cortex-A35, 60-100 ms a frame: next is skinning on the GPU
  inside the batch (a matrix palette in uniforms).
- F12 (Select on the handheld, R3 before) saves the next frame in `shots/`. `PUNISHER_INPUT` also moves the mouse
  (`MouseUp/Down/Left/Right`, 20 px a frame while held). `PUNISHER_DRAWLOG=f1,f2` logs every draw of those frames.
- **Level geometry disappearing** at some camera angles (floor and walls gone, the sky below the player when the
  camera looks down): reproduced on the desktop x86 build with a scripted mouse, so neither the Mali nor ARM. The
  draw log shows the game itself sending less level geometry (FVF 0x142 draws 682 → 77). Ruled out: all-zero mip
  levels, acos/asin out of domain (double vs the single precision D3D sets on Windows), the native math functions.
- **Cause found: a lifter bug** (fixed in `patches/pcrecomp/0015`). pcrecomp made `fcom`/`fcomp`/`fcompp`/`fucom*`/
  `ftst` set the integer flag state ('fcom'), as if they were `fcomi`. On x86 they write only the x87 condition
  codes. MSVC schedules the next compare between a `test ah, 0x41` and its jcc
  (`fcomp [x]; fnstsw ax; fcomp [y]; test ah, 0x41; fnstsw ax; fcomp [z]; jne`), so the jcc read the last compare
  instead of the test. In the engine that is `sub_0051E090`, which picks each frustum plane's test corner from the
  signs of the plane normal: with wrong codes the box-vs-frustum test (`sub_00512B90`) rejected visible boxes
  whenever a normal component changed sign, i.e. with the camera tilted. How it was found: the scripted mouse on the
  desktop; the draw log (fewer level draws); the engine's room visibility (`0x4A13C0` "Find visible rooms",
  portal walk `0x4A0DC0`, visible rooms in `0x75DA48[0x75EA64]`, logged with `PUNISHER_ROOMLOG=1`) showing every
  portal rejected; then the lifted C of `sub_0051E090`.
- The fix: those compares leave the flag state alone (`fcomip`/`fucomip` still set ZF/PF/CF). Two new
  `difftest` cases reproduce the interleaving; the full difftest suite against Unicorn: 248/248 match hardware
  (`RECOMP_CC` must link `-lm`). In the re-lifted code 91 branches had read an x87 compare straight instead of
  their flags: all gone. Desktop: looking down shows the alley floor, looking up the buildings and the sky.
- Device (seventh run): the level geometry stays with any camera angle.
- **Pad mapping covering every action.** The game's default keys come from `sub_0046D470` (a new profile's
  bindings: two keys per action at `+0x28 + 16 * id`, mouse button at `+0x30`); the controls menu's names and action
  ids are in the tables at `0x620A2C` / `0x620A64` with their strings at `0x74E9BC`. Defaults: fire Ctrl / left
  mouse, alt fire / offhand throw / throw held Z / right mouse, reload R, pickup weapon G, next weapon T, pistol 1,
  rifle 2, fine aim F, quick kill Q, grab / use E, release held N, jump / dodge Space, crouch C, slaughter mode Tab,
  move WASD or arrows, look and turn Home/End/Del/PgDn, holster unbound. `punisher.gptk` (PlayStation names by
  position): Start Esc, Select F12, circle Return, cross Space, square R, triangle T, R2 / L2 left / right mouse,
  L1 Q, R1 G, L3 C, R3 F, d-pad Tab / N / 1 / 2, left stick the arrows (moving in the game and in the menus), right
  stick the mouse. gptokeyb gives a button one key, and circle must confirm in the menus (Return) and be Grab / Use
  in the game (E): `PUNISHER_KEYALIAS="Return=E"` (set by the launcher) makes the host press E with Return.
- Device: with the new mapping the left stick (now the arrow keys) did not move the player. The game builds its key
  codes from `WM_KEYDOWN` (`sub_00534B90`: scan code from `lParam` bits 16-23, + 0x80 when bit 24, the extended-key
  flag, is set) and win32hle never set that flag, so every extended key (arrows, Home/End/Delete/Page Down, right
  Ctrl) arrived as its keypad twin. `hle_input_key` now takes the flag (VENDORED change 12). Desktop check with the
  scripted Up arrow: the player walks down the alley as with W.
- **Device benchmarks over SSH** (`scripts/bench_r36s.sh`, `R36S_HOST=ark@<address>`): the binary under test runs in
  `~/pbench` on the handheld (symlinks to the installed port, a fresh profile), EmulationStation stopped for the run,
  clocks at their top step, movies skipped, the desktop runs' menu inputs. The battery is checked before and after.
  The scripted run stops on the first tutorial hint, which pauses the game with the whole alley in view: 6,556 draws
  a frame, the same every frame, a steady scene to compare builds on. `PUNISHER_DRAWTIME=1` adds where the draws
  spend their time to the statistics line.
- **Draw cost on the device**, that scene (fps / time in our draw code a frame / of which GL draw calls):
  start 4.1 / 177 ms / 34 ms. The per-draw work, not the GL calls, was the cost, split between
  comparing the batch state (~3 KB a draw), walking the indices, copying and transforming the vertices, and
  setting up each batch (some 40 GL state calls). In order:
  - matrix palette: the batch's vertices stay in object space; each draw adds its WORLD(i) * VIEW matrices to a
    palette uniform (3 vec4 each, 256 matrices with the Mali's 1024 vertex uniform vectors) and the vertex shader
    blends them (index in a byte attribute `a_pi`): 4.7 / 140 / 41;
  - vertices copied as they are (one memcpy for a draw's range) and the state compared only when the setters
    changed it (`DEV->state_ver`, bumped by every setter that changes a value): 6.4 / 92 / 28;
  - GL state cache (only changed state is sent; per-program uniform values; reset after Clear, the blit,
    texture uploads): 6.8 / 83 / 26;
  - 16-bit indexed triangle strips read directly: 84% of this scene's draws are strips (the characters, FVF
    0x11A, 3 blend weights): 7.1 / 77 / 25.
  Left in that frame (141 ms): our draw code ~50 ms, GL draw calls 25 ms, Present 17 ms (blit and swap, waiting for
  the GPU), the game's own code and other calls ~47 ms.

### 2026-12-16 — batch cache, paired alpha passes, program binaries, profiling on the device

- The user's first gameplay on the device with the previous build: 10-15 fps in the alley with ~4,000 draws a
  frame, 3 s of stalls at the mission start (13 shaders compiled, ~230 ms each on the Mali).
- **Batch cache**: most of a frame's batches are the previous frame's again (same buffers, versions, ranges, in the
  same order). A batch is remembered by its draws (VB/IB object and version, first vertex, start index, count,
  type, palette index), with its vertices, palette indices and indices in GL buffer objects, and found by its first
  draw. While a new batch's draws are those of a cached one nothing is read or copied (only the palette is built);
  at the first different draw the draws so far are copied from their sources and the batch goes on the usual way,
  replacing the cached copy at its flush. A batch gets a GPU copy when its first draw was a batch's first draw in a
  recent frame; unused copies go after 120 frames. Resource versions now come from one counter (an object's
  version is never reused, even when a freed object's address is), and a Lock of a buffer the pending batch reads
  copies its draws first. Device, the steady scene: 7.1 -> 8.5 fps (95% of the draws from cached batches; vertex
  copy 10.5 -> 0.4 ms, GL draw calls 25 -> 16.5 ms). Off with `PUNISHER_NOBCACHE=1`.
- **Program binaries on disk** (`glGetProgramBinary`, GLES 3.2 on the Mali): `shadercache/` in the game directory,
  one file per program named by a hash of its sources and the GL renderer/version. Mission start on the second run:
  10 + 8 programs in 67 + 73 ms instead of 1,923 + 2,046 ms.
- **Native profiling on the device** (no perf there): `PUNISHER_PROF_NATIVE=1` with `PUNISHER_PROF` sends SIGPROF
  to the render thread every millisecond and records the program counter and link register, with the code mappings,
  in `prof_pcs.txt`; `scripts/prof_symbols.py` names them by function and library (copies of the device's libmali and
  libc for their dynamic symbols). Caveat found on the way: on this kernel a counter read (`cntvct_el0`) traps
  (~160 ns; `clock_gettime` ~250 ns), and the signals are delivered at those trap exits, so samples pile up in the
  vDSO and in blocking syscalls: read the vDSO share as "near a clock read", not as its cost. The guest-level
  buckets (lifted function / import) stay right.
- Findings and fixes:
  - indirect calls looked up two binary searches (CRT table, then the dispatch table) at every call, ~3%: a
    direct-mapped cache in `recomp_lookup_manual`, and `recomp_lookup` answers shim addresses at once (VENDORED 13);
  - `d3d8gl_draw` read the clock twice per draw for the statistics (14,000 reads a frame): the draw and GL times are
    now sampled one draw in 8 (exact with `PUNISHER_DRAWTIME`). 9.4 -> 9.6 fps;
  - the game's `rdtsc` (Havok-style timers, the frame-section timers of `sub_005259B0`) is only ~2 calls a frame.
- **What the GPU takes** (`PUNISHER_GPUTEST`): with a 1x1 scissor (no fragments) Present goes 17.5 -> 5.8 ms and the
  scene 9.6 -> 10.7 fps; without the batch draws at all, the CPU alone would do 15.8 fps (draw code 29 ms, the game's
  ~33 ms). The GL draw calls themselves cost ~45 us each in the driver.
- **Why batches end** (`PUNISHER_DRAWTIME=1` now counts it): of 403 flushes a frame, 235 at a texture change and 186
  at ZWRITEENABLE + ALPHAFUNC. The draw log shows the game's alpha-tested objects (FVF 0x142) drawn in two passes
  per object, alternating: Z writes on with alpha >= ref, then Z writes off with alpha < ref (the blended edge).
  **Paired batches**: a second batch opens for the other pass (state differing only in Z writes and alpha test), the
  draws go to whichever matches, both are drawn (older first) at the next other change. The two passes of an object
  cover disjoint pixels, so only the order of different objects' edges changes where they overlap. 403 -> 269 GL
  draws, 9.6 -> 10.6 fps; images unchanged. Off with `PUNISHER_NOPAIR=1`. What ends batches now is the texture
  (176 a frame: 186 textures in the scene).
- 16-bit textures (DXT1 and the 16-bit formats as 565 / 5551 / 4444): half the texture memory and upload, but no
  measurable gain in the scene (10.6 -> 10.7 fps): texture bandwidth is not what the GPU waits on.
- **Present waited for the whole frame's GPU work**: Present stays at ~17 ms with or without vsync
  (`PUNISHER_NOVSYNC=1`, no change), and CPU savings turned into fps one for one. The Mali is tile-based: it renders
  a framebuffer's draws only when it is flushed, so all of the frame's GPU work started at Present, after the CPU's.
  A `glFlush` every 64 GL draws (`PUNISHER_FLUSH_EVERY`, 0 = off) starts it during the frame: Present 17.1 -> 11.1
  ms, 10.7 -> 11.1 fps; every 32 draws gives 10.9 (each flush costs CPU and a tile reload).
- The day on the device, the bench scene: 7.1 -> 11.1 fps.
- Native profile after that (the bench scene): `pal_add` 6.7% (the WORLD * VIEW products in scalar code), `draw`
  4.6% (the FVF decoded at every draw). `pal_add` now multiplies 4 lanes at a time (GCC vector extension) and the
  FVF layout is decoded only when it changes.
- **Several textures in a batch**: draws whose state differs from the batch's only in the stage-0 texture join it
  (up to 8 textures; stage 0 the only stage; plain 2D textures, not render targets). Each vertex gets the slot of
  its draw's texture (a byte attribute `a_ts`, in the batch cache's copy too: the slot is part of a draw's key), the
  fragment shader picks the sampler by slot (an if-chain on `v_ts`; the slot is the same over a triangle and GPUs
  shade pixel quads of one triangle, so the branch does not split a quad and mipmapping keeps its derivatives). The
  paired alpha passes take several textures as well. Bench scene: 269 -> 121 GL draws, 11.1 -> 12.5 fps (with the
  two changes above), Present 11 -> 13 ms (the GPU's share grows). Off with `PUNISHER_NOMULTITEX=1`.
- **x87 stack as a window** (`RECOMP_X87_WINDOW`, an opt-in of the recompiler runtime): a push or pop moves an index
  instead of shifting the eight registers and their int64 shadows (~32 memory operations each). The game's math is
  all x87 (MSVC 7.1, D3DX's x87 paths: `sub_005A34ED` is `D3DXMatrixMultiply`, 3% of the frame). Every object must
  agree on the macro (in `build_host.sh`'s COMMON flags; the lifted objects have to be rebuilt by hand, the build
  only looks at the .c dates); win32hle no longer defines `g_st` and its saved registers keep the window position
  (VENDORED 14). Bench scene: 12.5 -> 13.8 fps (the game's code ~33 -> ~23 ms a frame); images unchanged.
- Full rebuild of the lifted code: 8 min for the desktop (-O1, 12 jobs), 39 min for the R36S (-O2, 8 jobs).

## 2026-12-18 — first play test of the multi-texture build, per-draw costs

- Play test on the R36S (37 minutes, the first mission): 20-23 fps in quiet scenes (15-20 before), 10-12 in the
  busiest (up to 8000 draws a frame, with 3 batches a frame stored in the batch cache: 460 KB uploaded, and GL draw
  calls up to 18 ms). The shader sources changed (multi-texture), so the first run compiled 118 programs again
  (24 s of stalls, 10 s at the mission's start); they load from `shadercache` afterwards.
- Where the main thread's time goes, from `/proc/<pid>/task/<tid>/stat` during the bench scene: the game thread
  80.6% user, 1.8% system; the Mali and audio threads a few percent. `strace -c` on it: about 110 system calls a
  frame (ioctl, futex, write, ppoll), nothing worth saving. The 22% of the native profile in a libc system call
  (and the vDSO's 4.5%) are a sampling artefact: SIGPROF is delivered on the way back from the kernel, so samples
  pile up at syscall and trap exits. `pal_add` (5%) and `draw` (3.8%) were the runtime's largest.
- `pal_add` reuses its last WORLD * VIEW products while `DEV->xform_ver` (bumped by SetTransform and
  MultiplyTransform when VIEW or a WORLD matrix changes) has not moved, and the batch's last palette entries without
  comparing them: about half of the draws. Bench scene: draw 32.5 -> 28.2 ms, 13.8 -> 14.6 fps.
- `PUNISHER_DRAWTIME` now splits the batch draw setup (GL setup, cache store, glFlush) and tells why a batch that
  ended at a stage-0 texture change could not take it as one more texture. Bench scene (with the timers' own cost,
  ~250 ns a clock read): state compare 4.1 ms, index walk 8.1, batch draw setup 8.9 of which `setup_draw` 7.4 and
  glFlush 0.5; GL draw calls 8.2. Per GL draw the CPU pays some 130 us (setup and the draw call). Of the 98 batches
  a frame that end at a texture change, 81 change other state too (TEXTUREFACTOR 37, the stage's COLOROP and
  arguments 20-27, ADDRESSU/V 24), 9 have their 8 textures, 8 involve a render target.
- An experiment uploading 1 palette matrix instead of all (wrong images, timing only): draw 28.2 -> 24.8 ms, the GL
  draw calls only 0.6 ms less: `glUniform4fv` itself costs about 3.4 ms a frame for the 150 KB of matrices.
- **Palette in a uniform buffer** (GLES 3): the fixed-function shaders become GLSL ES 3.00 through a prologue
  (`#define attribute in`, `varying out`/`in`, `texture2D texture`, an `out` colour), the palette a std140 block
  bound from a 4 MB ring buffer written with unsynchronised `glMapBufferRange` (orphaned at the wrap).
  Bench scene: draw 28.2 -> 25.9 ms, 14.6 -> 15.4 fps; images unchanged. `PUNISHER_NOUBO=1` keeps the uniform
  array. The programs' sources changed again: one more first run of compiles.
- Unused program binaries are deleted after 30 days (a loaded one is touched).
- Of the 81 batches a frame ended by a stage-0 texture change together with other state, 28 differ only in
  TEXTUREFACTOR, 2 only in sampler states. A multi-texture slot is now a texture and a texture factor: the vertex
  shader picks the slot's factor from `u_tfs[8]` and passes it (`v_tf`) to the fragment shader, where it stands
  for `u_tfactor`. Bench scene: 121 -> 93 GL draws, draw 25.9 -> 23.9 ms, 15.4 -> 15.7 fps (Present 13.0 -> 13.8:
  the GPU's share again). Images unchanged.
- With 93 GL draws a frame, a glFlush every 24 or 12 GL draws (instead of 64) is worse: 15.3 and 15.1 fps (draw
  +1.5 ms, Present not shorter). The flushes cost CPU and Present stays at ~13 ms: the GPU's work is now about as
  long as the CPU's.
- **The GPU is now as long as the frame.** `PUNISHER_GPUTEST=1` (no fragments): Present 13.8 -> 1.7 ms, 15.7 ->
  19.4 fps; that is the CPU's own limit today. `PUNISHER_NOMULTITEX=1`: Present 11.0 ms but draw 31.8 ms: Present is
  only the GPU work left when the CPU is done, so a slower CPU shortens it. The last CPU savings gave little fps for
  that reason (TEXTUREFACTOR slots: -2 ms of draw, +0.3 fps). The slot and its factor are now `flat` varyings (GLSL
  ES 3.00) and the sampler choice a binary tree of compares (3 for 8 slots instead of a chain of 7): no measurable
  change (15.6 fps), the chain was not the GPU's cost.
- **Where the GPU's time goes** (bench scene, `PUNISHER_GPUTEST` modes that leave out one kind of batch; images
  wrong, timing only; baseline 15.6 fps, Present 13.7 ms):
  - 3, no blended batches (nearly the whole scene): 20.0 fps, Present 6.4. 4, nothing into other targets than the
    back buffer: 23.4 fps, Present 1.8 (the game draws its scene into a 640x480 texture, `rt10404FA0`, and copies
    it to the back buffer and to another surface with one quad each at the end).
  - 5, bilinear instead of trilinear: no change. 9, blending off: no change. 7, no 256x256 pass (1370 draws of
    skinned characters at the start of the frame, the character shadows' texture): no change.
  - 6, no alpha-tested batches (4381 draws, the world and characters): 16.6 fps, Present 12.0.
  - 8, no blended batches without alpha test into the scene: 18.3 fps, Present 8.1, GL draw calls 3.7 ms. Of
    those, 10 the screen-space ones (HUD, the hint box, a full-screen darkening quad, the "Gamma Correction Pass"):
    15.9 fps, Present 12.8; 11 the world ones: 17.8 fps, Present 8.8. Comparing desktop frames with and without
    them: the street lamp's volumetric light (the cone, the pool of light on the ground, the haze), 9% of the
    pixels but layer over layer. No fog in that scene: their fragment shader is a texture times a colour; the cost
    is fill.
- A lower internal resolution, to cut the fill: the game reads "Resolution Width/Height" from
  `Software\THQ\The Punisher` (its setup program's values; missing, it runs at 640x480). With 512x384 written
  there it creates its device at that size and then hangs after the first frame, on the desktop and on the R36S
  (a stuck process that only SIGKILL ends). Dropped.

## 2026-12-19 — flush interval again, internal resolution scale

- Without the glFlush every 64 GL draws (`PUNISHER_FLUSH_EVERY=0`): 15.5 -> 12.5 fps, Present 13.7 -> 18.8 ms (with
  `PUNISHER_DRAWTIME=1`, which adds CPU time, but the longer Present is the GPU's: it waits for the end of the frame
  to start). Kept at 64; 24 and 12 were worse too.
- Discarding the depth at the end of a pass (`glInvalidateFramebuffer`) was not tried: the game comes back to the
  same target and depth within a frame, and nothing tells when a depth is no longer needed. At 640x480 the store is
  about 1.2 MB a pass, well under a millisecond.
- `PUNISHER_SCALE` (percent): the GL textures of the targets of the back buffer's size (the back buffer, the scene
  texture and their depth) are made smaller and the window blit enlarges the result. The game keeps seeing 640x480
  surfaces: the viewport and the clear rectangles are scaled in `bind_targets`/`d3d8gl_clear`, readbacks sample the
  smaller texture, pre-transformed vertices go through the viewport unchanged. Desktop at 75% (480x360), enlarged
  bilinearly and compared with full size: 1-1.7% of the pixels off by more than 16 on the stable frames (the
  softer edges), no other difference. R36S bench scene: 15.5 -> 16.9 fps, Present 13.7 -> 9.2 ms, draw unchanged.
  The launcher sets 100 (off); users can lower it.

## 2026-12-19 — the GL thread

- GPU load while the bench scene runs at 75% (`/sys/class/devfreq/ff400000.gpu/load`, every 2 s): 0-61%, about
  20-25% on average. The GPU was not the limit: Present's 9-14 ms were the game's thread waiting at the swap (the
  Mali driver's swap waits for the frame's rendering), with the GPU idle while the CPU built the frame.
- All GL calls moved to a thread of their own (`PUNISHER_GLTHREAD`, see "the GL thread" in d3d8_gl.c). The game's
  thread batches as before and queues each batch with a copy of its state (bsig, the lights it uses), palette and
  arrays (handed over, the batch takes others from a pool); clears, Present and the draws that are not batched
  (with a copy of the vertex range and the indices, rebased) are queued too. The cache entries are made by the
  game's thread, their buffers by the GL thread; eviction queues the delete. Locks of textures, UpdateTexture,
  CopyRects, resource frees and readbacks wait for the queue (the texture upload reads guest memory on the GL
  thread); locks of render targets and depth surfaces no longer flush (the game locks the back buffer every
  frame). The GL code reads the device through a per-thread pointer: the game's device on the game's threads, a
  copy filled by each queued command on the GL thread. At most one frame in flight.
- R36S bench scene, full size: 15.5 -> 19.5 fps with the batches queued but the unbatched draws (4 a frame) run
  synchronously (each one waited for the whole queue: draw 25.6 ms on the game's thread), 22.9 fps with those
  queued too (draw 14.8 ms, no waits; the GL thread busy 28 ms of the 44 ms frame, 14 of them in the swap). At 75%
  scale: 23.2 fps; the game's thread is the limit now (its own code about 29 ms, the batching 15).
- Desktop (surfaceless EGL): frames 1500, 12000, 13290 the same as before (0-0.13% of pixels), the others differ
  by timing as usual.
