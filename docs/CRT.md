# The CRT of pun.exe: native replacement

Decision of 2026-11-02: the Microsoft C library linked statically into `pun.exe` (MSVC 7.1, libcmt) **is not
lifted** where the game uses it. Every CRT function the game's code calls is replaced by a native implementation
in the runtime. List in `config/crt_native.txt`.

## Why

- Part of the CRT (`0x5db000`-`0x5dffff`, 20 KB) is encrypted by SecuROM in the retail exe: it cannot be lifted.
  It holds 136 needed functions, among them the startup, `malloc`/`free`, the `printf` engine and the C++
  exception handler.
- CRT functions are standard and documented: reimplementing them by behaviour is simpler and safer than
  imitating MSVC's internals.
- Many are hot spots (`_ftol2` from 664 functions, `sprintf` from 629, `__security_check_cookie` from 1010):
  as native ARM code they are faster than lifted x86 code.

## Where the CRT is in the exe

- Code: `0x5da314` (`_cfltcvt_init`) - about `0x5e9f60`. Then come the `msacm32` thunks (`0x5e9f6a`-
  `0x5e9fb2`), a few game functions and, from `0x5ea600`, the game's EH funclets and dynamic initializers.
- The CRT never calls the game's code, with two exceptions: the startup calls WinMain (`0x4de940`) and the
  initializers/`atexit` call game functions through pointers.
- The game enters the CRT at **82 points from code** plus `_purecall` (79 vtable slots). Of these, 13 are
  `msacm32` thunks and 3 are game functions: they stay lifted.

## Native startup (in place of `WinMainCRTStartup`, `0x5dd508`)

The original (encrypted) startup does, in order: `_heap_init`, `_mtinit`, `_RTC_Initialize`, `_ioinit`,
`GetCommandLineA`, environment, `_setargv`, `_setenvp`, `_cinit`, `GetStartupInfoA`, `_wincmdln`,
`GetModuleHandleA(NULL)`, **WinMain**, `exit`.

The native startup must:
1. initialize the native CRT (heap, stdio, per-thread errno, "C" locale);
2. run the game's C++ initializers: table `__xc_a`-`__xc_z` = `0x61e000`-`0x61e7b4` (493 entries, null
   pointers to skip). Entries that point into the CRT (`0x5da314`-`0x5e9f60`) must be skipped or replaced: they
   initialize the original CRT, which we do not use. The C table `__xi` (`0x61e7b8`-`0x61e7d0`) is CRT only;
3. call `WinMain(GetModuleHandleA(NULL), NULL, command line, SW_SHOWDEFAULT)`;
4. call `exit` with the returned value (runs the functions registered with `atexit`, in reverse order).

## Constraints for the native implementations

- **Structures visible to the game**: the game's code and the standard C++ library linked into the game
  (iostream, `basic_filebuf`) use inline macros that read the `FILE` fields (`_ptr`, `_cnt`, `_base`, `_flag`,
  `_file`) and call `_flsbuf`, `_lock_file`, `_fseek_nolock`, `_output`, `_getptd` directly. The native stdio must
  therefore keep every `FILE` **in guest memory with the MSVC 7.1 layout** and implement `_flsbuf`/`_filbuf` with
  the same semantics. `stdin`/`stdout`/`stderr` are `_iob[0..2]` at `0x679970`.
- **ctype tables**: `isdigit` and similar macros can be inline and read `_pctype` directly; the "C" locale tables
  are static data in `.data` and stay valid.
- **`errno`**: `_errno()` returns a pointer into guest memory, per thread.
- **`setjmp`/`longjmp`** (`_setjmp3` from 4 functions, `longjmp` from 13): they need a runtime mechanism to jump
  back across frames of lifted code. Probably used by an image or audio library for error handling; to be
  checked.
- **Exceptions**: the game throws no C++ exceptions (no `_CxxThrowException` in the exe). `__CxxFrameHandler`
  can be a stub that reports the event. `_SEH_prolog`/`_SEH_epilog` must be implemented because the game's code
  uses them to build its frame: they must leave the stack and `ebp` exactly as the original does.
- **Non-standard conventions**: `_chkstk` takes the size in `eax`; `_ftol2` reads `st(0)` and returns
  `edx:eax`; `_CIacos`/`_CIasin`/`_CIpow` work on the x87 stack; `_allmul` is stdcall (`ret 0x10`).
- **Math**: `ceil`, `floor` and `pow` have an SSE2 path and an x87 path in the original; the native result must
  match the x87 one within 64-bit rounding.

## To be confirmed

- `0x5dbcfa` as `_CIpow` and `0x5de412` as `__report_gsfailure` (names with `?` in `config/crt_native.txt`).
- WinMain = `0x4de940` (used as a seed in `config/seeds.txt`).
- Real use of `setjmp`/`longjmp`.
