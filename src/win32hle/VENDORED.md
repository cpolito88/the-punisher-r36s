# win32hle copied from pcrecomp

- Origin: https://github.com/sp00nznet/pcrecomp, `runtime/win32hle/`, commit `ef3f0da` (2026-10-30). MIT license.
- Local changes (search the sources for `punisher-port`):
  1. `host_lite.c`: `recomp_lookup_manual` made `__attribute__((weak))`, because the port provides its own
     version with the native CRT overrides (`src/crt/`).
  2. `compat_35548b8.h` (new): `typedef V128 xmm_t;` to build with the `recomp32` headers of pcrecomp
     `35548b8` + R36S patches, which our lifting uses.
  3. `user32.c`, creating a main window that is already visible: besides making it active it sends it
     `WM_ACTIVATEAPP`, `WM_NCACTIVATE` and `WM_ACTIVATE` like Windows (before, only `ShowWindow` sent them).
     The Punisher creates its window with `WS_VISIBLE` and without these messages stays paused forever.
  4. `bink.c`, decoder-less variant: with `HLE_BINK_SKIP=N` every movie lasts at most N frames (at least 2; to
     reach the menus quickly during development; 30 lets menus with looping previews respond); without the
     variable the black movie lasts as long as the original. With `win32hle_trace` on, `BinkOpen` prints the file.
  5. `host_lite.c`: `hle_release_hook`, called when a thread gives up the machine (outermost `mach_leave`,
     `hle_block_begin`). The GL renderer uses it to release its context: The Punisher draws the loading screen
     from a `timeSetEvent` callback, which win32hle runs on another thread.
  6. `dsound.c`, DirectSound 8: `CoCreateInstance(CLSID_DirectSound8)` gives the same object as
     `DirectSoundCreate`, with the extra methods of `IDirectSound8` and `IDirectSoundBuffer8` (`SetFX` answers
     `DSERR_CONTROLUNAVAIL`). No 3D interfaces: The Punisher positions its sounds itself with volume and pan.
  7. `module.c`: `msacm32`, `dinput8` and `d3d8` among the system DLLs, because The Punisher delay-loads
     `msacm32.dll` (`LoadLibraryA` + `GetProcAddress`) and otherwise does not find the ADPCM codec.
  8. `bink.c`, ffmpeg variant (`HLE_WITH_FFMPEG`, the minimal ffmpeg of `scripts/setup_ffmpeg.sh`): Bink 1.6's
     `BinkCopyToBufferRect` and three-argument `BinkSetVolume`, a single YUV -> RGB converter for both copies with
     more surface types (24, 32/32A, 32R/32RA, 4444, 5551), and `HLE_BINK_SKIP` here too.
  9. `winmm.c`: `timeKillEvent` waits for a callback under way only with `TIME_KILL_SYNCHRONOUS`, like Windows
     and Wine. The Punisher stops its sound timer (`TIME_PERIODIC`) while holding the critical section the
     callback enters: with the wait always on it was a deadlock (no sound, sometimes the game stuck on entering
     the briefing).
  10. `host_lite.c`: `hle_release_hook` gets an argument, 1 when the machine is given up by `hle_yield` (the
     renderer keeps its GL context there unless another thread asked for it); `hle_mach_owner` and
     `hle_in_import` for the sampling profiler (`src/host/prof.c`).
  11. `winmm.c`: `mmioOpenA` maps the file (private `mmap` over a `hle_vm_reserve` range) instead of reading it
     whole; `mmioClose` releases the range. The Punisher opens its 455 MB `music.vpp` at every music change.
  12. `user32.c`: `hle_input_key` takes the extended-key flag in bit 8 of `scan` and puts it in bit 24 of the
     key messages' `lParam`. The Punisher reads its keys from `WM_KEYDOWN` (scan code, + 0x80 when extended): without
     the flag the arrows, Home/End/Delete/Page Down and the right Ctrl were the keypad keys.
  13. `host_lite.c`: `recomp_lookup` answers NULL at once for the shims' synthetic addresses (0x7F000000 up),
     without the binary search (the port's `recomp_lookup_manual` caches the other lookups).
  14. `host_lite.c`: builds with `RECOMP_X87_WINDOW` (the x87 stack as a window over a buffer, defined by
     `recomp_types.h`): `g_st` is not defined here then, and the saved registers keep the window position.
  15. `pe_loader.c`: weak `hle_pe_file_hook(path, &file, &len)`, called on the file's bytes before mapping.
     The port uses it to take the player's retail `pun.exe` as it is (`src/host/retail_exe.c`).
- Check: with changes 1-5 the 12 selftests passed in 64-bit based mode (see `docs/RUNTIME.md`).
- 2026-11-13, changes 6-9: selftests built with `HLE_BASED=1` and
  `CC="gcc -DRECOMP_GENERATED_CODE -I<recomp32> -include compat_35548b8.h"`: 8/12 pass; `disk`, `gdi`, `host` and
  `win32hle` fail on the previous version too (same command), so they do not depend on these changes.
- Update only when needed, rerunning the selftests.
