# The Punisher (2005, PC) for the R36S

A static recompilation of the PC version of **The Punisher** (Volition/THQ, 2005, Direct3D 8) to run natively
on the **R36S** and similar RK3326 handhelds (aarch64, Mali-G31, 1 GB RAM) as a PortMaster-style port.

The game's x86 code is translated to C with [pcrecomp](https://github.com/sp00nznet/pcrecomp) and built for
aarch64, together with this project's runtime: a Win32 layer, a native C runtime, Direct3D 8 on OpenGL ES,
DirectInput 8, DirectSound 8 with the MS-ADPCM codec, and Bink movies through a minimal FFmpeg.

## Status

- Playable on an R36S with dArkOS, at the original 640x480: about **23 fps** in the first level with the CPU,
  GPU and memory at their top clocks. The game's own code on the in-order Cortex-A35 is now the main limit.
- Menus, movies, audio and the pad controls work. It is still being play-tested: expect rough edges.
- A desktop Linux build (x86-64, in Docker) is used for development and debugging.

Technical log in [`docs/NOTES.md`](docs/NOTES.md), the original plan in [`plan.md`](plan.md).

## Installing

### What you need

- An R36S or another RK3326 handheld with **ArkOS or dArkOS** and [PortMaster](https://portmaster.games/)
  installed (PortMaster's `gptokeyb` turns the pad into the keyboard and mouse the game expects).
- **Your own copy of the game**: the original PC release on 3 CDs, **v1.00, English**, installed on a PC. From
  the game's installation folder you need two things:
  - `pun.exe`, as it is (4,673,536 bytes, SHA-1 `357f8e68168376ecd4f4ff3b4157f95862ddd0f1`);
  - the `dvd_pc` folder (about 1.9 GB).

  Any other exe (patched, cracked or no-CD exes included) is refused. No game file is included in the release.

### Steps

1. Download `ThePunisher-R36S-<version>.zip` from the
   [latest release](https://github.com/cpolito88/the-punisher-r36s/releases/latest).
2. Put the handheld's SD card in your PC and open the `ports` folder: on ArkOS and dArkOS it is in the
   `EASYROMS` partition (on the device, `/roms/ports`; on two-card setups, the second card).
3. Unzip the release there. You get:
   ```
   ports/The Punisher.sh
   ports/punisher/            (punisher, punisher.gptk, libs/, README.txt, licenses/)
   ```
4. Copy `pun.exe` and the whole `dvd_pc` folder from your game installation into `ports/punisher/`:
   ```
   ports/punisher/pun.exe
   ports/punisher/dvd_pc/
   ```
5. Put the card back in the handheld, restart EmulationStation (or the device) so the Ports menu picks up the new
   entry, and start **The Punisher**.

The first start takes a little longer: the shaders are compiled and cached in `ports/punisher/shadercache/`.
Saves stay in `ports/punisher/profiles/`.

### If it does not start

The launcher writes `ports/punisher/log.txt` (the previous run's in `log.prev.txt`). Look at its last lines:

| In the log | What to do |
|---|---|
| `missing .../pun.exe` or `missing .../dvd_pc/data/misc.vpp` | Step 4: `pun.exe` and `dvd_pc/` go straight into `ports/punisher/` |
| `is not the retail pun.exe v1.00` | The exe is another version or modified: copy the one installed from the original CDs |
| nothing about the game, `gptokeyb=none` | PortMaster is missing: the game starts but the pad does nothing |

Issues and logs are welcome on the [issue tracker](https://github.com/cpolito88/the-punisher-r36s/issues).

## Controls

| Pad | Action |
|---|---|
| Left stick | Move |
| Right stick | Camera / aim (mouse) |
| R2 / L2 | Fire / alternate fire, aim, throw |
| R1 | Next weapon |
| L1 | Quick kill |
| Cross | Jump / dodge |
| Circle | Grab / use; confirm in the menus |
| Square | Reload |
| Triangle | Pick up weapon |
| L3 / R3 | Crouch / fine aim |
| D-pad | Slaughter mode (up), release held (down), pistol (left), rifle (right) |
| Start | Pause, back in the menus |
| Select | Screenshot (`ports/punisher/shots/`) |
| Select + Start | Quit |

The mapping is in [`ports/r36s/punisher/punisher.gptk`](ports/r36s/punisher/punisher.gptk).

## Launcher options

Set in `ports/The Punisher.sh`:

| Variable | Default | Effect |
|---|---|---|
| `PUNISHER_SCALE` | `100` | 3D scene resolution in percent of 640x480 (25-99 draws it smaller and enlarges it) |
| `PUNISHER_GLTHREAD` | on | `0` issues the GL calls from the game's thread (the slower behaviour before the GL thread) |
| `PUNISHER_PROF` | `0` | Every N frames, where the game's thread spends its time, in the log (costs some CPU) |

## Building it yourself

The releases are built with `scripts/release.sh`. To build the binary yourself, from your own retail `pun.exe`:
Linux (WSL2 works) with Docker and [uv](https://docs.astral.sh/uv/), about 16 GB of RAM and 10 GB of free disk.
The first build takes around half an hour, most of it compiling the two largest generated files.

```sh
docker build -t punisher-build -f docker/Dockerfile.build docker   # build image (Ubuntu 22.04, aarch64 cross-compiler)
uv run scripts/prepare_exe.py /path/to/pun.exe                      # -> work/punisher.analysis.exe
scripts/setup_pcrecomp.sh                                           # pcrecomp 35548b8 + patches/pcrecomp -> work/pcrecomp

# the rest runs in the container:
run() { docker run --rm --user $(id -u):$(id -g) -e HOME=/tmp -v "$PWD:/src" -w /src punisher-build "$@"; }
run scripts/lift.sh work/punisher.analysis.exe work/lift            # x86 -> C, in work/lift/gen
run scripts/setup_ffmpeg.sh aarch64                                 # minimal FFmpeg for the Bink movies
run scripts/build_r36s.sh                                           # -> build/r36s/punisher
run scripts/stage_r36s.sh                                           # -> work/r36s/ports/, ready for the card
```

`prepare_exe.py` does not modify your exe: it writes an analysis copy with the SecuROM-redirected import calls
rebuilt from `config/securom_imports.txt` and the encrypted CRT block replaced (the runtime provides those
functions natively). The binary does the same in memory when it is given the retail exe
(`src/host/retail_exe.c`). Details in [`docs/BINARY_REPORT.md`](docs/BINARY_REPORT.md), section 11.

`work/`, `gen/` and `build/`, where everything derived from the game ends up, are excluded from git.

## Layout

- `src/win32hle/` — Win32 layer from [pcrecomp](https://github.com/sp00nznet/pcrecomp) (changes in `VENDORED.md`)
- `src/d3d8/` — Direct3D 8 on OpenGL ES; `src/crt/` — native CRT; `src/shims/` — DirectInput 8, ACM, Bink, user32
- `src/host/` — startup, SDL input, profiler, watchdog
- `scripts/` — exe preparation, lifting, builds, desktop runs (`run_host.sh`) and device benchmarks
- `config/` — CRT overrides, seeds, SecuROM import table; `patches/pcrecomp/` — recompiler patches
- `ports/r36s/` — launcher and pad mapping; `docs/` — reports and the work log

## Credits and licenses

This project's code is under the MIT license ([`LICENSE`](LICENSE)). It builds on
[pcrecomp](https://github.com/sp00nznet/pcrecomp) and on the R36S work of
[nfsu2-recompiled-r36s](https://github.com/manuelpllull/nfsu2-recompiled-r36s); third-party code and licenses are
listed in [`THIRD_PARTY.md`](THIRD_PARTY.md) and [`LICENSES/`](LICENSES/).

The Punisher and all game material are the property of their respective owners (THQ/Volition, Marvel). This
project is not affiliated with them.
