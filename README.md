# S3S2SCAL

**S3S2SCAL** (*S3 Secondary Stream Scaler*) is a virtual VGA and VBE LCD scaling driver for MS-DOS, implemented as a JEMM386 loadable module (`S3S2SCAL.DLL`) with a real-mode DOS control utility (`S3S2SCAL.COM`).

When active, `S3S2SCAL.DLL` switches your laptop's primary display to native flat-panel resolution once and keeps that panel timing locked. Inside JEMM386's 32-bit Ring-0 kernel, it presents a virtual IBM VGA and Virtual VBE 1.2/2.0 adapter to DOS software and scales dirty scanlines onto the locked LCD using either GPU hardware video overlays (`savage_ix_s2`, `ct_hiqv`) or an MMX/MMX2-accelerated CPU scaler (`cpu`).

It covers standard and tweaked DOS text modes (`00h..03h`, `07h`, custom fonts, `160x100`, `40x30`, `80x43`/`80x50`), CGA (`04h..06h`), EGA/VGA planar graphics (`0Dh..12h`), 256-color VGA (`13h`, `Mode Q`, `Mode X`/`Y`), and DOS-extender / VBE 1.2 & 2.0 modes smaller than the panel (`8bpp` linear/banked and compatible `15/16bpp`). Switching to full-panel (`>= panel`) or `24/32bpp` SVGA/VBE modes automatically hands hardware cleanly back to the application for native passthrough.

## Why Use S3S2SCAL?

- **Clean full-screen LCD scaling**: Replaces tiny unscaled centered boxes or uneven, shimmering BIOS flat-panel expansion with smooth hardware overlay scaling or crisp software scalers (`Scale2x`/`Scale3x`/`Scale4x`, Bilinear, Nearest Neighbor).
- **Resilient across DOS mode switches & register tricks**: Because VGA BIOS calls (`INT 10h`), ports (`0x3B4..0x3DF`), and video memory (`0xA0000..0xBFFFF`) are virtualized inside JEMM386, games that change modes or program hardware registers directly (Mode X, split-screen, pel panning, custom fonts) never break or reset panel scaling.
- **Flexible aspect ratio & pixel-art control**: Uses `4:3` full-screen framing by default, with optional `16:10` letterboxing (`LB1610`) for `200`- and `400`-line modes (`320x200`/`640x400`) and optional AdvanceMAME `ScaleNx` integer scaling (or prefiltering ahead of hardware overlays).
- **Smooth native-refresh scrolling**: Locks scanout to the LCD's native refresh (typically `60 Hz`) rather than letting `70 Hz` DOS modes judder against a fixed-`60 Hz` panel.
- **Fast & battle-tested**: Hardware overlays offload scaling to the GPU with zero CPU scaling overhead, while the `cpu` backend combines `MMX2`/`MMX` SIMD kernels, `IA32_PAT` Write-Combining (`WC`), and dirty-row / page-table idle gating. Hardware-verified with real DOS games including *Quake* (v1.08), *Warcraft I* & *Warcraft II*, *SimCity 2000*, *Grand Theft Auto*, *Scorched Earth*, *The Lost Vikings*, and *Commander Keen*.

## Supported Hardware

`S3S2SCAL.DLL` automatically selects the best backend for your graphics hardware (`AUTO` default):

| Backend | Target Hardware | How It Scales |
| --- | --- | --- |
| `savage_ix_s2` *(auto)* | **S3 Savage/MX & Savage/IX**<br>(`0x5333:0x8C10..0x8C13`, e.g., IBM ThinkPad T22 `0x8C12`) | Hardware Secondary Stream `RGB565` double-buffered overlay over a `16bpp` native primary mode (optional `ScaleNx` prefilter). |
| `ct_hiqv` *(auto)* | **Chips & Technologies HiQV**<br>(`CT65550`, `CT65554`, `CT65555`, `CT68554`, `CT69000`, `CT69030` — `0x102C:0x00E0/00E4/00E5/00F4/00C0/0C30`, e.g., Compaq Armada 1700 `CT65555`) | Hardware Multimedia Playback Engine `RGB565` overlay over an `8bpp` native primary mode (optional `ScaleNx` prefilter). |
| `cpu` *(fallback / `CPU`)* | **Any VBE 2.0+ graphics adapter**<br>supporting `16bpp` (`RGB565`) or `15bpp` (`RGB555`) LFB modes | Software `Scale4x`/`Scale3x`/`Scale2x`, Bilinear, or Nearest Neighbor (`MMX2 > MMX > Scalar`) with `IA32_PAT` Write-Combining. Auto-detects S3 (`0x8A20..0x8D0F`) and C&T HiQV panel sizes, or caps at `MAXW`/`MAXH` (`1024x768` default). |

### System Requirements

- **DOS**: MS-DOS 7.1 / FreeDOS / PC-DOS with `HIMEM.SYS` (XMS).
- **Memory Manager**: **JEMM386 v5.87+** (`JEMM386.EXE` + `JLOAD.EXE`; do not load another EMM386/V86 monitor alongside JEMM386).
- **CPU**: i586+ (`MMX` and `MMX2` are detected automatically via `CPUID`; scalar fallback is available via `NOMMX`).

## Quick Start

### 1. Prepare Runtime Files

1. Download `JEMM386.EXE` and `JLOAD.EXE` from the [Jemm v5.87+ releases](https://github.com/Baron-von-Riedesel/Jemm/releases).
2. Download the prebuilt archive from the [S3S2SCAL releases page](https://github.com/torule/s3s2scal/releases) — or build `build/S3S2SCAL.DLL` and `build/S3S2SCAL.COM` yourself (see [Building from Source](#building-from-source)).
3. Copy `JEMM386.EXE`, `JLOAD.EXE`, `S3S2SCAL.DLL`, and `S3S2SCAL.COM` into `C:\S3S2SCAL\`.

### 2. Configure `CONFIG.SYS` and `AUTOEXEC.BAT`

Add JEMM386 and `S3S2SCAL.DLL` to `CONFIG.SYS`:

```ini
DEVICE=C:\WINDOWS\HIMEM.SYS /TESTMEM:OFF
DEVICE=C:\S3S2SCAL\JEMM386.EXE NOEMS I=TEST X=TEST SPLIT
DEVICE=C:\S3S2SCAL\JLOAD.EXE C:\S3S2SCAL\S3S2SCAL.DLL
DOS=HIGH,UMB
```

Load-time flags (such as `ON` or `ON LB1610`) can also be appended directly to the `JLOAD.EXE` line. Add `C:\S3S2SCAL` to your `PATH` in `AUTOEXEC.BAT`:

```bat
SET PATH=%PATH%;C:\S3S2SCAL
```

### 3. Control Scaling at Runtime

Use `S3S2SCAL.COM` from the DOS prompt with one or more space-separated flags:

```bat
S3S2SCAL ON
S3S2SCAL ON LB1610
S3S2SCAL ON SCALENX
S3S2SCAL ON CPU SCALENX MAXW:1400 MAXH:1050
S3S2SCAL STATUS
S3S2SCAL OFF
```

Common flags (shared identically between `JLOAD.EXE` and `S3S2SCAL.COM`):

- `ON` / `OFF` — Enable virtualized scaling immediately, or deactivate and restore native BIOS video.
- `LB1610` / `NOLB1610` — Letterbox `200`- and `400`-line modes to `16:10` (`4:3` fullscreen when off).
- `[NO]SCALENX` (or `[NO]SCALE4X`, `[NO]SCALE3X`, `[NO]SCALE2X`) — Enable AdvanceMAME integer scaling (`Scale4x > Scale3x > Scale2x > Bilinear > NN`; prefilters into hardware overlays).
- `AUTO` / `SAVAGE_IX_S2` (`S2`) / `CT_HIQV` / `CPU` — Select the scaling backend (`AUTO` chooses `savage_ix_s2` > `ct_hiqv` > `cpu`).
- `MAXW:n` / `MAXH:n` — Override target VBE panel bounds (`320..2048` x `200..2048`).
- `[NO]VBE` — Enable (`VBE`, default ON) or disable (`NOVBE`) Virtual VBE 1.2/2.0 and bare-VCPI scaling for modes smaller than the panel.
- `[NO]VSYNC70` — Opt-in (`NOVSYNC70` default OFF) synthetic `70.09 Hz` `0x3DA` VBlank for `200`/`350`/`400`-line VGA modes while keeping physical scanout at `~60 Hz`.
- `STATUS` / `DBG` — Show active configuration, backend/scaler/LFB status, or detailed Virtual VGA/VCPI/`#PF` diagnostics.

The build also produces four optional companion utilities in `build/`: `S3S2DEMO.COM` (33-slide visual regression suite), `S3S2TEST.COM` (24-check automated self-test), `S3S2MARK.COM` (Ring-0 scanout benchmark), and `S3FPEXP.COM` (standalone S3 Savage flat-panel expansion register tool that works even without JEMM386 or `S3S2SCAL.DLL` installed).

## Documentation

- [**User Guide**](docs/USER_GUIDE.md) — Supported and unsupported modes, complete `JLOAD` and `S3S2SCAL.COM` command reference, DOS extender compatibility notes (`DOS/4GW`, `DOS/32A`, bare-VCPI boundaries), test/benchmark tools, and `S3FPEXP.COM`.
- [**Architecture & Inner Workings**](docs/ARCHITECTURE.md) — Deep dive into JEMM386 JLM hooks, hardware overlay programming (`savage_ix_s2`, `ct_hiqv`), CPU/SIMD scalers, Virtual VGA (`#PF` planar emulation, I/O port trapping, clean-room IBM `VPT`), Virtual VBE 1.2/2.0 + VCPI `PT0` mirroring, and scanout renderers.
- [**Development Log**](docs/DEVELOPMENT_LOG.md) — Chronological engineering log covering hardware reverse-engineering, chipset quirks, performance tuning, and hardware-verified games/demos.
- [**Potential Improvements**](docs/POTENTIAL_IMPROVEMENTS.md) — Design notes and caveats for future enhancements (SuperSavage/Savage4 two-BAR support, high-resolution 4 MB Savage margin, small-panel hardware testing).

## Building from Source

Requires an x86/x86_64 Linux host with `i686-w64-mingw32` cross-tools (in `PATH`, or pass `TOOLCHAIN=/path/to/mingw-prefix`), GCC (`gcc -m16`), 32-bit GNU binutils (`>= 2.39`, `as --32`, `ld -m elf_i386`, `objcopy`), and Python 3:

```bash
make clean && make
# Custom toolchain path:
make clean && make TOOLCHAIN=/path/to/mingw-prefix
# Build binaries + release zip & SHA-256 checksum:
make clean && make release
```

Outputs in `build/`:
- `build/S3S2SCAL.DLL`
- `build/S3S2SCAL.COM`
- `build/S3S2DEMO.COM`
- `build/S3S2TEST.COM`
- `build/S3S2MARK.COM`
- `build/S3FPEXP.COM`
- `build/s3s2scal-<version>.zip` and `.sha256` *(via `make release`)*

## Repository Layout

- `VERSION` — Single source of truth for the base semantic version embedded across binaries and release archives.
- `src/` — JLM Ring-0 driver (`jlm_main.c`, `jlm_stubs.S`, `jlm.def`), display backends (`hw_backend.h`, `hw_savage_s2.c`, `hw_ct_hiqv.c`), CPU/SIMD scalers (`scaler_cpu.c`, `scaler_simd.S`), Virtual VGA/VBE subsystem (`vga_virt.c`, `vga_virt.h`), shared parser & version helpers (`cmd_parse.h`, `version.h`), and 16-bit `.COM` runtime/utilities (`com16_rt.*`, `com16.ld`, `s3s2*_main.c`, `s3fpexp_main.c`).
- `tools/` — Build helper (`pe2px.py`) that patches MinGW `-shared -nostdlib` PE DLLs to JLoad `PX` format and stamps image version fields.
- `docs/` — User guide, architecture deep dive, development log, and future improvement notes.

## License

Licensed under the [MIT License](LICENSE). Runtime dependency [Jemm](https://github.com/Baron-von-Riedesel/Jemm) (`JEMM386.EXE` / `JLOAD.EXE`) is distributed separately under its own license.
