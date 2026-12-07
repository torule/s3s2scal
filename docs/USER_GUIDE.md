# S3S2SCAL User Guide

**S3S2SCAL** (*S3 Secondary Stream Scaler*) is a JEMM386 JLM (Jemm Loadable Module) and real-mode DOS control utility for **S3 Savage/MX & Savage/IX** laptops (`savage_ix_s2`, PCI `0x5333:0x8C10..0x8C13`, such as `0x8C12` on IBM ThinkPad T22), **Chips & Technologies HiQV** laptops (`ct_hiqv`, PCI `0x102C:0x00E0/00E4/00E5/00F4/00C0/0C30`, such as Compaq Armada 1700), and VBE 2.0+ **CPU Primary-LFB** (`cpu`) systems under MS-DOS.

---

## 1. What S3S2SCAL Does

Laptop LCD expansion often produces uneven scaling, shimmer, or fixed-aspect borders in low-resolution DOS modes, and resets whenever a game invokes `INT 10h` or reprograms VGA registers.

When active, `S3S2SCAL.DLL`:
1. Switches the Primary Display stream once to native flat-panel resolution (or `<= MAXW x MAXH`: `16bpp` on `savage_ix_s2`/`cpu`, e.g. `1024x768` VBE `0x4117`; `8bpp` on `ct_hiqv`, e.g. `1024x768` `0x0105` or `800x600` `0x0103`) and keeps that panel timing locked.
2. Virtualizes strict IBM VGA BIOS calls (`INT 10h`, blocking SVGA OEM `5Fh`/`6Fh`/`70h` probes), non-aliasing VGA I/O ports (`0x3B4..0x3DF` restricted to `SR00..04`, `GC00..08`, `CR00..18`), and VGA video memory (`0xA0000..0xBFFFF`) inside JEMM386's 32-bit Ring-0 kernel.
3. Renders the virtual VGA framebuffer and scales dirty rows (`Scale4x`/`3x`/`2x`, `Bilinear`, or `Nearest`) onto the locked LCD (`4:3` fullscreen by default, or `16:10` letterboxed in `LB1610` mode for `200`-line and `400`-line modes), using hardware `RGB565` overlay double buffers on `savage_ix_s2` and `ct_hiqv` or `IA32_PAT` Write-Combined Primary-LFB (`MMX2 > MMX > Scalar`) scanouts on `cpu`.
4. Provides **Virtual VBE 1.2/2.0 & Bare-VCPI DOS Extender support** (`VBE` **ON** by default): serves `8bpp` banked VBE 1.2 / linear VBE 2.0 and backend-compatible `15/16bpp` VBE 2.0 modes `< panel` from a Write-Back XMS linear framebuffer (with a resident `4F0Ah` VBE 2.0 Protected-Mode Interface table `S3S2VPM` and VCPI `PT0` / PAT WB patching), cleanly reports strict IBM VGA (no extended SVGA chipset) so SciTech UVBELib / `UVCONFIG.EXE` installers fall back to VBE 2.0, and steps aside automatically for native passthrough on `>= panel`, `24/32bpp`, or incompatible SVGA modes (or whenever `NOVBE` is set).

---

## 2. What It Supports (and What It Does Not)

### Supported Modes & Features
- **Text modes & tweaked text**: `00h..03h` (40x25 / 80x25, 16 colors, EGA/VGA `8x8` / `8x14` / `8x16` ROM fonts for 80x25, 80x28, 80x43, 80x50, custom user-defined fonts via `INT 10h AH=11h AL=00h/10h` and direct Plane-2 `0xA0000` or sequential `0xB8000`/`0xB0000` font RAM access including hardware ALU ops, plus `SR03` 512-glyph dual font banks), **`160x100` 16-color text-cell mode** (`CRTC 0x09` `char_h=4` / up to `100` rows with blink disabled), **tweaked double-scanned `40x30` (`320x240`) tile-map text mode** (`CRTC 0x09=0x87`, `CRTC 0x13=0x15`, `SR01=0x09`, `AC10=0x24`, e.g. [*Tiny Demo*](https://github.com/mills32/Tiny-Demo)), smooth vertical text scrolling via **`CRTC 0x08` Preset Row Scan**, smooth horizontal text panning & animated split-screen via **`CRTC 0x13` virtual pitch + `AC13` (both 9-dot `8,0..7` and 8-dot `0..7`) + `Line Compare` (`CRTC 0x18`/`0x07`/`0x09`) + `AC10` bit 5 `PPM`** (e.g. Tseng `VDIAG.EXE`), plus monochrome Mode `07h` (`0xB0000`). Includes blinking hardware underline/block cursor, VGA cursor-shape emulation, blinking attributes, `INT 10h AH=1Bh` dynamic state queries, and BIOS TTY / scroll / cursor-position calls.
- **CGA graphics**: Modes `04h` (`320x200` 4-color), `05h` (cyan/red/white), and `06h` (`640x200` 2-color, both BIOS and direct-register switches), including palette/intensity selection (`0x3D9`, `INT 10h AH=0Bh`, and `INT 10h AH=10h` / `0x3C0` Attribute Controller overrides) and BIOS window scroll/clear (`AH=06h/07h`).
- **EGA/VGA planar 16-color & monochrome graphics**: Modes `0Dh` (`320x200`), `0Eh` (`640x200`), `0Fh` (`640x350` monochrome planar at `0x3B4`/`0x3BA`, non-blinking, `AC12 = 0x05`), `10h` (`640x350`), `11h` (`640x480` 2-color), and `12h` (`640x480` 16-color). Includes full `#PF` planar Read Modes `0/1` and Write Modes `0/1/2/3`, latches, ALU ops (`SET/AND/OR/XOR`), rotate, Set/Reset, Bit Mask (`GC08`), Host Odd/Even CPU addressing (`SR04[2]=0`/`GC05[4]=1`), CRTC `Byte`/`Word`/`DW` `MA` addressing (`CR14[6]`, `CR17[6:5]`), `AC12` Color Plane Enable (including `AC12=0` blanking), `AC10` P54S + `AC14` bank switching, `SR01` bit 5 (`Screen Off`) & `0x3C0` `PAS=0` blanking, `CRTC 0x11` bit 7 (`CR00..07` write-protection), `Line Compare` + `AC13` split/pan, `INT 10h` palette preservation (`BL=31h`) & gray-scale summing (`BL=33h`/`AX=101Bh`), and multi-page BIOS flipping (`INT 10h AH=05h`).
- **256-color VGA & Mode X / Tweaked modes**: Standard chained `320x200` (`Mode 13h`), chained **`Mode Q` (`256x256`)**, unchained planar **Mode X / Mode Y** (`320x200`, `320x240`, `360x240`, `320x400`, plus dynamic `CRTC 0x09` `MAX_SCAN_LINE` vertical stretch down to `32` lines as in [*CUTE_DEMO*](https://github.com/mills32/CUTE_DEMO-MS-DOS)), hardware split-screen (`Line Compare` `CRTC 0x18/0x07/0x09`), smooth horizontal pel panning (`AC13`), and full 6-bit VGA DAC palette + **`0x3C6` Pel Mask** programming (`0x3C6..0x3C9` and `INT 10h AX=1010h..101Ah`).
- **DOS/4GW & Protected-Mode (`bare VCPI`) + Virtual VBE 1.2/2.0 (`VBE` default `ON`)**: Works under `JEMM386.EXE` + `S3S2SCAL.DLL` without requiring an external DPMI host:
  - **Linear VGA in DOS/4GW** (*Warcraft I* Mode `13h`, Mode `Q`, CGA, Text) via DOS/4GW `PT0` window mirroring (`DE01h`/`DE05h`/`DE0Ch`), `IVT[0x08]` reflected-tick capture, `P_DIRTY` bypass during PM, and anti-tear `0x3C8`/`0x3C7` DAC readback.
  - **8bpp Palettized VBE 2.0 Linear Framebuffer (`0x4100`, `0x4101` `640x480x8`, `0x4103`, OEM `< panel`)** (*Quake v1.08* under `CWSDPMI`, *Warcraft II*) backed by a `64 KB`-aligned contiguous Write-Back XMS LFB (`2048`/`1024`/`512 KB`), a 32-byte DOS UMB `INT 67h` trampoline (`S3S2I67`, preserving `EMMXXXX0`/`EMMQXXX0`) that automatically upgrades client DPMI `0800h` LFB mappings from UC to cached PAT Write-Back (`P_PCD=0, P_PWT=0`), and a resident 256-byte VBE 2.0 `4F0Ah` Protected-Mode Interface table (`S3S2VPM`, required by SciTech UVBELib 5.x games such as *Warcraft II*).
  - **8bpp Palettized Banked VBE 1.2 (`0x0101`, `0x0100`, `0x0103`)** (*SimCity 2000*) via `INT 10h AX=4F05h` and V86 `WinFuncPtr` far-call (`Simulate_Far_Ret`), with VCPI `CR3`/`DE05h`/`PT0` (`0xA0..0xAF` + `0xB8..0xBF`) mirroring and cached PAT Write-Back LFB pages.
  - **Non-palettized 15/16bpp VBE 2.0 modes (`320x200..800x600`, strictly `< panel`, within backend VRAM capacity)** (*Grand Theft Auto* `GTA24.EXE`, verified on Compaq Armada 1700 `ct_hiqv` and IBM ThinkPad T22 `savage_ix_s2`): `16bpp RGB565` & `15bpp RGB555` on `savage_ix_s2`, `ct_hiqv`, and `16bpp` `cpu`; `15bpp RGB555` on `15bpp`-only `cpu` (`555 -> 565` lossless SWAR expansion when primary is `565`). Strict IBM VGA register bounds (`SR00..04`, `GC00..08`, `CR00..18`) and SVGA OEM `INT 10h` probe blocking (`5Fh`/`6Fh`/`70h`) ensure `UVCONFIG.EXE` cleanly reports `"No supported SuperVGA chip detected!"` and falls back to VBE 2.0 instead of generating a hardware-specific `univbe.drv`. Modes `>= panel`, `24/32bpp`, or when `NOVBE` is configured pass through cleanly to native hardware VBE.

### Unsupported / Out of Scope
- **HBlank / scanline beam racing ("copper bars" / mid-frame palette splits)**: Frame-buffered Secondary Stream scanout renders once per frame/vblank rather than per horizontal scanline (`0x3DA` bit 0).
- **`AC11` overscan border color**: Tracked in register state (`0x3C0` index `0x11` and `INT 10h AH=10h/0Bh`) but not drawn around the scaled frame, because the Secondary Stream maps only the active display rectangle (`src_w x src_h`) without an outer VGA overscan border.
- **9-dot `720x400` VGA text spacing (`SR01` bit 0 = `0` / `AC10` `LGA`)**: Text cells are rasterized at 8 pixels wide (`640x400` for 80 columns) rather than 9-dot `720x400` box-drawing column extension.
- **Custom graphics-mode BIOS glyph vectors (`INT 1Fh` / `INT 43h` / `AH=11h AL=20h..24h`)**: While custom text-mode fonts (`AH=11h AL=00h/10h`, `SR03`, and Plane-2 `0xA0000`/`0xB8000` RAM) are supported, BIOS text plotting inside graphics modes (`AH=09h/0Ah/0Eh/13h`) always uses the captured `8x8`/`8x14`/`8x16` ROM fonts.
- **4-bank row-scan interleave (`CRTC 0x17` bit 1 = `0`) & Hercules `720x348` graphics (`0x3BF`)**: 2-bank CGA (`CRTC 0x17` bit 0 = `0`, `0x2000` interleave) is supported, whereas vendor-specific `0xB0000` Hercules graphics and 4-bank `0x4000` row-scan substitution are intentionally out of scope (avoiding `0xB000..0xB7FF` UMB conflicts).
- **Graphics-mode pixel blinking (`AC10` bit 3 in Mode `0Fh` / planar graphics)**: Blinking attributes (`AC10` bit 3) are supported in text modes (`00h..03h`, `07h`), not in planar graphics modes (non-blinking Mode `0Fh` `640x350` geometry at `0x3B4`/`0x3BA` and `AC12 = 0x05` plane masking are supported).
- **x87 FPU / MMX / SIMD, `MUL`/`DIV`, and 486 `CMPXCHG`/`XADD` operands on unchained planar VRAM (`0xA0000..0xAFFFF`)**: The `#PF` planar emulator supports 8/16/32-bit integer, bitwise, shift (`SHL`/`SHR`/`SAR`/`ROL`/`ROR`/`RCL`/`RCR`/`SHLD`/`SHRD`), bit-scan/bit-test (`BSF`/`BSR`/`BT*`), `SETcc`, table-lookup (`XLATB`), stack (`PUSH`/`POP`), and string (`MOVS`/`STOS`/`LODS`/`CMPS`/`SCAS`) instructions, but intentionally omits `MUL`/`IMUL`/`DIV`/`IDIV` (avoiding Ring-0 `#DE` fault hazards), `CMPXCHG`/`XADD`, and x87/MMX/SSE memory operands on unchained planar `0xA0000` (linear Chain-4 Mode `13h` and CGA `0xB8000` are direct-mapped and support all CPU instructions natively).
- **Direct Savage MMIO/PCI tools or vendor-specific SVGA drivers**: Programs that bypass VGA and write S3 extended CRTC/MMIO registers or PCI config space directly (for example vendor-specific S3 register/expansion utilities) are not virtualized and will show a blank screen while virtualization is active. Run `S3S2SCAL OFF` before launching them.
- **Native VBE passthrough cases (`>= panel` or `24/32bpp` or `NOVBE`)**: VBE modes `>=` the active panel size (e.g., `1024x768`), `24/32bpp` direct-color modes, hardware-unsupported geometries, or all VBE modes when `NOVBE` is set trigger automatic passthrough—virtualization deactivates on `4F02h` so native adapter VBE drives the display directly.

### Known Bare-VCPI Architectural Boundaries (Explicit)
1. **Planar Mode `X` / EGA planar modes inside DOS/4GW under bare VCPI**: Because JEMM386 runs bare-VCPI protected-mode clients (`DOS/4GW`) at `CPL=0` under the client's own `IDT` and `CR3` page tables, JEMM's V86 `#PF` handler cannot intercept protected-mode `0xA0000` accesses, and `S3S2SCAL` intentionally never writes `P_PRES=0` into DOS/4GW's `PT0` (which would crash the DOS extender). Real-mode/V86 planar EGA & Mode `X`, plus DOS/4GW linear VGA (`Mode 13h`, Mode `Q`, CGA, Text) and linear/banked VBE 1.2/2.0 (`8/15/16bpp`), are fully supported; direct planar register/latch graphics executed inside `CPL=0` protected mode are outside bare-VCPI `#PF` trapping.
2. **Direct protected-mode `0x3C8/0x3C9` DAC writes on non-Savage/non-HiQV `cpu` cards with 16bpp gamma-LUT RAMDACs**: On `savage_ix_s2` and `ct_hiqv` (where 16bpp primary/overlay scanout bypasses the palette LUT) and for standard VBE `4F09h` / BIOS `1010h/1012h` calls on all backends, palette tracking is completely clean. On a third-party `cpu`-backend card whose 16bpp primary DAC still passes through the 256-entry LUT as a gamma/palette table, direct `CPL=0` protected-mode port `out 0x3C8/0x3C9` instructions bypass V86 I/O trapping and mutate that physical RAMDAC LUT, which can tint or darken the scaled output (use `NOVBE` or standard VBE `4F09h`/BIOS palette calls on such cards).
3. **`18.2 Hz` `IRQ 0` refresh floor on completely idle / cutscene frames**: Protected-mode DOS/4GW games with mouse polling (`INT 33h`), banked `4F05h`/`WinFuncPtr` writes, `4F07h` page flips, `0x3DA` retrace waits, or post-EOI `DE0Ch` interrupt returns pump up to `~60 Hz` (PIT-calibrated). A completely idle protected-mode cutscene with zero `INT 33h`, VBE, or post-EOI transitions between timer ticks safely settles to the `18.2 Hz` `IRQ 0` timer baseline.

### DOS Extender Compatibility Notes
1. **Older `DOS/4GW` builds (e.g., Nov 1993 `DOS/4GW Professional` shipped with *SimCity 2000*)**: Early `DOS/4GW` extenders can suffer internal object/extended-memory page collisions on larger-RAM systems, crashing after the Maxis splash screen independently of `S3S2SCAL`. Replacing `DOS4GW.EXE` with a later `DOS/4GW` release (or `DOS/32A`) resolves the crash.
2. **`DOS/32A` VCPI page tables when spawning child programs (e.g., `GTA24.EXE` -> `UVCONFIG.EXE`)**: By default `DOS/32A` allocates `64` VCPI page tables, consuming `256 KB` of conventional DOS memory on larger-RAM laptops (such as ThinkPad T22). When `GTA24.EXE` spawns `UVCONFIG.EXE` (~`340 KB` needed), this leaves too little conventional memory and triggers `Error 278.374: error generating univbe.drv`. Reducing `DOS/32A`'s VCPI page tables from `64` to `4` with `DOS/32A`'s setup tool (`SS`)—or running `GTA24 /NOUNIVBE`—resolves the issue.

---

## 3. Requirements

### Hardware
- **Option A (`savage_ix_s2`, default when detected)**: S3 Savage/MX or Savage/IX family (PCI vendor `0x5333`, device IDs `0x8C10..0x8C13`).
- **Option B (`ct_hiqv`, default on C&T HiQV laptops)**: Chips & Technologies HiQV family with integrated Multimedia Playback Engine (PCI vendor `0x102C`, device IDs `0x00E0` `CT65550`, `0x00E4` `CT65554`, `0x00E5` `CT65555`, `0x00F4` `CT68554`, `0x00C0` `CT69000`, `0x0C30` `CT69030`). Automatically selects an **`8bpp` VBE LFB Primary mode** (e.g. `0x0105` `1024x768x8` on `>= 2 MB` VRAM, or `0x0103` `800x600x8` on `1 MB` `CT65550`) with a pure-black palette entry `0` for borders, and feeds off-screen **`16bpp RGB565`** double buffers directly into the hardware overlay (`CT_HIQV-Direct` with `H/V` interpolation, `CT_HIQV-NN` when `NOBILINEAR` is set, `ScaleNx+CT_HIQV`, or `Bilin+CT_HIQV` / `NN+CT_HIQV` when downscaling).
- **Option C (`cpu`, automatic on other systems or via `CPU` flag)**: Any VBE 2.0+ adapter supporting `16bpp` (`5:6:5`) or `15bpp` (`1:5:5:5`) LFB modes up to the detected S3 (`0x8A20..0x8D0F` `SR31[4]`/`SR61/69`) or C&T HiQV (`FR01[1]`/`FR20/25/30/35`) panel size or `MAXW`/`MAXH` bounds (`1024x768` default).

### Software
- **DOS**: MS-DOS 7.1 / FreeDOS / PC-DOS with `HIMEM.SYS` (XMS).
- **Memory Manager**: **JEMM386 v5.87+** (`JEMM386.EXE` + `JLOAD.EXE`, available from the [Jemm releases page](https://github.com/Baron-von-Riedesel/Jemm/releases)). Do **not** load another EMM386/V86 monitor alongside JEMM386.
- **CPU**: i586+ (MMX and SSE1/`MMX2` used automatically via `CPUID` when enabled; scalar fallback available via `NOMMX`).

---

## 4. Installation & Boot Configuration

1. Download `JEMM386.EXE` and `JLOAD.EXE` from the [Jemm releases page](https://github.com/Baron-von-Riedesel/Jemm/releases), obtain the S3S2SCAL binaries from the [S3S2SCAL releases page](https://github.com/torule/s3s2scal/releases) (or [build from source](#7-building-from-source)), and copy the runtime files to `C:\S3S2SCAL\`:
   - `JEMM386.EXE` *(from Jemm)*
   - `JLOAD.EXE` *(from Jemm)*
   - `build/S3S2SCAL.DLL`
   - `build/S3S2SCAL.COM`
   - `build/S3FPEXP.COM` *(optional standalone hardware flat-panel expansion utility)*
   - `build/S3S2DEMO.COM` *(optional 33-test visual regression slide deck)*
   - `build/S3S2TEST.COM` *(optional 24-check automated non-visual self-test)*
   - `build/S3S2MARK.COM` *(optional backend performance benchmark)*
2. Configure `CONFIG.SYS`:
   ```ini
   DEVICE=C:\WINDOWS\HIMEM.SYS /TESTMEM:OFF
   DEVICE=C:\S3S2SCAL\JEMM386.EXE NOEMS I=TEST X=TEST SPLIT
   DEVICE=C:\S3S2SCAL\JLOAD.EXE C:\S3S2SCAL\S3S2SCAL.DLL
   DOS=HIGH,UMB
   ```
   > **Note on JEMM386 UMB options:** Use `I=TEST X=TEST SPLIT` rather than forcing `I=B000-B7FF`, which can conflict with hardware or TSRs that touch the monochrome `0xB000` range.
3. Add `C:\S3S2SCAL` to `PATH` in `AUTOEXEC.BAT`:
   ```bat
   SET PATH=%PATH%;C:\S3S2SCAL
   ```

### Unified Load-Time (`JLOAD.EXE`) & Runtime (`S3S2SCAL.COM`) Configuration Flags
`S3S2SCAL.DLL` (`CONFIG.SYS` / `JLOAD`) and `S3S2SCAL.COM` accept the **same space-separated flags** (optional leading `/` and `:` or `=` on `MAXW`/`MAXH`):
- `ON` / `OFF` — Enable or disable virtualized scaling.
- `LB1610` / `NOLB1610` — `16:10` letterbox for `200`-line and `400`-line modes (always active on hardware overlay backends `savage_ix_s2` and `ct_hiqv`; applies to `Bilinear` and `NN` in `cpu`).
- `AUTO` / `SAVAGE_IX_S2` (`S2`) / `CT_HIQV` / `CPU` — Select scaling backend (`AUTO` prioritizes `savage_ix_s2` > `ct_hiqv` > `cpu`).
- `SCALE4X`/`NOSCALE4X`, `SCALE3X`/`NOSCALE3X`, `SCALE2X`/`NOSCALE2X`, `SCALENX`/`NOSCALENX` — Enable/disable AdvanceMAME `ScaleNx` integer scalers (default `OFF`; precedence `Scale4x > Scale3x > Scale2x > Bilinear > NN` when fitting on screen). In `cpu` mode, `ScaleNx` renders centered `1:1` integer-scaled output up to `panel_w x panel_h` (e.g. `320x200 -> Scale3x 960x600` on `1024x768`). In `savage_ix_s2` and `ct_hiqv` modes, `ScaleNx` acts as a prefilter into the hardware overlay (bounded by `816` px on `savage_ix_s2` and `1024` px + double-buffered VRAM fit on `ct_hiqv`).
- `BILINEAR` / `NOBILINEAR` — Enable/disable software `Bilinear` (or hardware `CT_HIQV` overlay interpolation; falls back to `NN` / `CT_HIQV-NN` when disabled).
- `MMX` / `NOMMX`, `MMX2` / `NOMMX2` — Enable/disable `MMX` and `MMX2` (`PSHUFW`/`PMOVMSKB`/`MOVNTQ`) runtime dispatch (both `ON` by default; `NOMMX` disables both).
- `VBE` / `NOVBE` — Enable/disable DOS/4GW & Virtual VBE 1.2/2.0 scaling (`VBE` **ON** by default; allocates an XMS linear framebuffer and hooks `INT 67h` VCPI + `INT 33h` mouse polling while virtualized).
- `VSYNC70` / `NOVSYNC70` — Enable/disable synthetic `70.09 Hz` `0x3DA` VBlank synthesis on standard VGA modes (`NOVSYNC70` **OFF** by default so scanout paces smoothly at physical `60 Hz`; enable `VSYNC70` for games whose OPL3 music or timing locks onto `70 Hz` VBlank polling).
- `MAXW:nnnn` / `MAXH:nnnn` — Cap target VBE panel width (`320..2048`) and height (`200..2048`); defaults to detected native S3 or C&T HiQV panel size when active, else `1024x768`.

> **Note:** On systems without Savage or C&T HiQV hardware, `S3S2SCAL.DLL` automatically selects the `cpu` backend unless `SAVAGE_IX_S2` / `S2` or `CT_HIQV` is explicitly forced on `JLOAD`. While scaling is enabled (`Scaling=ON`), switching to a hardware-passthrough SVGA/VBE mode (`>=` panel, `24/32bpp`, or any `>= 0x100` mode when `NOVBE` is set) temporarily suspends virtualization and automatically re-activates it when returning to a standard VGA or virtual VBE mode.

> **Note on `MTRRLFBE` & `IA32_PAT`:** On CPUs supporting `IA32_PAT`, `S3S2SCAL` maps LFB pages with hardware Write-Combining (`WC`) via `PA5`, accelerating `savage_ix_s2`, `ct_hiqv`, and `cpu` scanouts without changing global MTRRs. `S3S2SCAL` still forwards read-only VBE queries (`4F00h`/`4F01h`) to the VBIOS for passthrough utilities.

---

## 5. Runtime Usage (`S3S2SCAL.COM`)

Run `S3S2SCAL` from DOS with one or more space-separated tokens:

```text
S3S2SCAL [ON | OFF | LB1610 | NOLB1610 | AUTO | SAVAGE_IX_S2 | S2 | CT_HIQV | CPU |
          [NO]SCALE4X | [NO]SCALE3X | [NO]SCALE2X | [NO]SCALENX | [NO]BILINEAR |
          [NO]MMX | [NO]MMX2 | [NO]VBE | [NO]VSYNC70 | MAXW:n | MAXH:n | APPLY | STATUS | DBG | /?]
```

| Command | Effect |
| --- | --- |
| `ON` / `OFF` | Enable & virtualize immediately, or deactivate and restore native BIOS video mode. |
| `LB1610` / `NOLB1610` | Enable `16:10` letterboxing on `200`/`400`-line modes (`4:3` when off). |
| `AUTO` / `SAVAGE_IX_S2` (`S2`) / `CT_HIQV` / `CPU` | Switch between hardware overlay (`savage_ix_s2` or `ct_hiqv`) and CPU Primary-LFB scaling (`AUTO` picks best detected). |
| `[NO]SCALE4X/3X/2X/NX` | Toggle integer `ScaleNx` modes (`Scale4x > Scale3x > Scale2x > Bilinear > NN`; acts as a prefilter into the hardware overlay on `savage_ix_s2` and `ct_hiqv`). |
| `[NO]BILINEAR` | Toggle software `Bilinear` or hardware `CT_HIQV` overlay interpolation (falls back to `NN` / `CT_HIQV-NN` when disabled and no `ScaleNx` fits). |
| `[NO]MMX`, `[NO]MMX2` | Toggle `MMX` and `MMX2` SIMD dispatch (`MMX2 > MMX > Scalar`). |
| `[NO]VBE` | Enable (`VBE`, default ON) or disable (`NOVBE`) Virtual VBE 1.2/2.0 modes `< panel`. |
| `[NO]VSYNC70` | Synthesize `70.09 Hz` `0x3DA` VBlank on standard VGA modes (`NOVSYNC70` default OFF) while keeping display scanout throttled to `~60 Hz`. |
| `MAXW:n`, `MAXH:n` | Override maximum VBE LFB resolution (`320..2048` x `200..2048`). |
| `APPLY` | Re-apply backend/scaler geometry immediately (or activate if enabled). |
| `STATUS` *(or no args)* | Print `Scaling`, `Backend`, `LB1610`, active `VBE` mode/`WxHxBPP`, `MaxBounds`, `View`, active & enabled scalers, SIMD tier, `LFB` (`WC`/`WT`), adapter registers, and `VBE/PM` (`XmsLFB`, virtual VBE mode, VCPI `PT0` status). |
| `DBG` | Dump virtual VGA registers, recent `INT 10h` calls, tick/scanout/VCPI/VBE counters (`[20..23]`: client `CR3`/`PT0` or `INT 67h` vectors, `DE01h`/`DE0Ch`/PM-tick counts, post-EOI/DAC-sync/frame cycles, and `4F05h`/`4F07h`/PAT-WB page count + `INT 67h` tier), and `#PF` diagnostics (`stdout`). |
| `/?` | Print command usage help. |
| `JLOAD -u S3S2SCAL.DLL` | Unload the JLM dynamically from memory and restore native video. |

### Multiple Commands Example
```bat
S3S2SCAL ON LB1610
S3S2SCAL ON CPU SCALENX MAXW:1400 MAXH:1050
S3S2SCAL ON S2 SCALENX LB1610
```
Activates virtualized scaling immediately with `16:10` (`1024x640`) letterboxing strictly on `200`-line and `400`-line modes (non-`200/400`-line modes such as `320x240`, `360x240`, `256x256` Mode `Q`, `640x350`, and `640x480` remain `1024x768` `4:3`).

### Visual Regression Slide Deck (`S3S2DEMO.COM`)
```bat
S3S2DEMO [/D:secs] [/M] [/?]
```
Interactive 33-test visual regression slide deck organized into **Text (`T1`–`T10`) -> CGA (`T11`–`T12`) -> EGA (`T13`–`T18`) -> VGA (`T19`–`T31`) -> Virtual VBE (`T32`–`T33`)** groupings ordered by complexity (with red text/UI backgrounds reserved strictly for errors). Compares **Info -> Native (Unscaled) -> Scaled 4:3 -> Scaled `LB1610` (`16:10` on `200/400`-line modes)** across text (`80x25` Mode `03h` + CGA cursor emu & VBE `4F00h/4F01h` passthrough, `40x25` Mode `01h`, `80x43` 350-line `VDE=343`, `80x50` 8x8, `CRTC 0x08` vertical scroll, `CRTC 0x13`/`0x18` + `AC13`/`AC10` `PPM` horizontal pel pan & animated split-screen curtain, `160x100`, direct Plane-2 `0xA0000`/`0xB8000` font RAM + `SR03` 512-glyph banks, [*Tiny Demo*](https://github.com/mills32/Tiny-Demo)-style double-scanned `40x30` `320x240` tile-map text with 2D `CR08+AC13` scroll + split + Plane-2 `GC03=0x10` ALU OR sprites, and `/M`-guarded monochrome Mode `07h` `0xB0000`), CGA (`04h`, `06h`), EGA (`0Dh`, `0Fh` `640x350` monochrome planar `0x3B4`/`0x3BA` page flip, `10h` page flip, `AC12/14` + `AC12=0x00` & `0x3C0` `PAS=0` blanking, 64 KB Host Odd/Even `GC06=0x07` + CRTC Word `MA<<1`, and `0Dh` split+pan+WM3/XOR/RM1+`#PF` opcode self-test), VGA (`11h` + BIOS `AH=06h/07h/0Eh` gfx scroll, `12h`, `13h`, `0x3C6` Pel Mask + `REP OUTSB` DAC, live Chain-4 -> Unchained `DW` (`CR14=0x40` `MA<<2`) + `BL=31h` palette keep & `AX=101Bh` grayscale summing, `256x256` Mode `Q`, `320x200` Mode `X`, `320x240`, `CRTC 0x09` `240<->60`-line vertical stretch, `360x240`, `320x400`, triple-buffered Mode `Y` latch copy, and Lost Vikings Mode `X` split+pan), and Virtual VBE (`0101h` `640x480x8` banked + `4F09h` BGRX shaded bouncing sphere, and `0111h`/`0110h` `640x480x16/15` banked 3D shaded bouncing sphere), each with an animated visual test:
- `/D:N` — Set auto-advance delay in seconds (`0..99`, default `10`; `0` starts paused).
- `/M` — Enable the Mode `07h` (`0xB0000` monochrome) test (`T10`); disabled by default to avoid `B000-B7FF` UMB conflicts.
- `SPACE` — Pause / resume auto-advance.
- `LEFT` / `RIGHT` — Move through slides.
- `ESC` — Open the scrollable text-mode test index (`UP`/`DOWN`, `1-9`/`A-X` where `A`=10..`X`=33, `ENTER` to jump); press `ESC` again to exit cleanly.

> **Note on native smooth-scroll slides (`T5`, `T6`, `T9`, `T18`, `T31`)**: On fixed-`60 Hz` laptop panels, unscaled (`OFF`) `~70 Hz` VGA modes (`03h`, `0Dh`, `13h`) exhibit normal `70 Hz -> 60 Hz` panel cadence judder, whereas `S3S2SCAL ON` locks scanout to the `60 Hz` native VBE output and paces cleanly against vblank.

### Automated Non-Visual Self-Test (`S3S2TEST.COM`)
```bat
S3S2TEST [/I] [/M] [/O:file] [/?]
```
Runs 24 automated checks (`ST01`–`ST24`) covering everything that does not require visual inspection: CPU/timer/ROM font, `S3S2SCAL.DLL` V86 API + bottom-of-`IVT[0x10]` TSR chaining/isolation + V86 PTE `P_DIRTY` idle gating, BIOS modes `03h`/`01h`/`80x50`/`80x43` (`VDE=343` & `AX=1111h` round-trip)/`200`-line double-scan/`07h`, Plane-2 `0xA0000`+`0xB8000` aliases & ALU OR, `0x3DA`/`AC` `PAS=0` R/W & flip-flop reset, `CR0C`/`CR0D` R/W + `CR00..16` timings (plus `CRTC 0x11` protect lock and SVGA extended-register non-aliasing when `S3S2SCAL` virtualization is active, `ST09`), `0x3C6`/`0x3C7`/`REP OUTSB` DAC, BIOS `AH=10h` + `AX=101Bh`/`BL=33h` grayscale summing + `BL=31h` AC/DAC preservation + trapped `0xA0000` guest pointers, `AH=1Bh` state & VBE `4F00h/4F01h`, CGA `04h`/`06h` banks, Chain-4 <-> Mode `Y`/`X` sync + `#PF` Chain-4 (`DW=0`) + CRTC Word mode, Planar Write Modes `0/1/2/3` + Read Mode `1` + Host Odd/Even (`p0..p3`), Modes `0Fh` & `11h` monochrome/2-color BIOS gfx, `#PF` opcode suite (`BT*`/`BSF`/`BSR`/`SHLD`/`SETcc`/`XLATB`/`MOVZX`/`SCASB`/`PUSH`/`POP`), Virtual VBE `1.2` 256-byte canary + `2.0` `4F00h/4F01h` + resident `4F0Ah` PM table (`ST21`), `0101h` `4F05h`/`WinFuncPtr` banking (`ST22`), `4F06/4F07/4F08/4F09h` BGRX (`ST23`), `16/15bpp` `0111/0110` + `03h` return (`ST24`), and `S3S2SCAL DBG` unhandled `#PF` delta == `0` (`ST20`):
- *(default)* — Run all 24 checks, print the plain-text report to `stdout` (redirectable via `S3S2TEST > REPORT.TXT`), and exit with DOS errorlevel `0` (`PASS`) or `1` (`FAIL`).
- `/O:file` *(or positional `file`)* — Also write the plain-text report to `file` (exits with errorlevel `2` on write failure).
- `/I` — Display an interactive 25-row scrollable color-coded summary UI (`UP`/`DOWN` to scroll, green header on pass, red background strictly on failure, `W` saves `SELFTEST.TXT` or `/O:file`, `R` re-runs, `ENTER`/`ESC` exits).
- `/M` — Enable `ST07` (Mode `07h` `0xB0000`/`0x3BA` check; skipped by default to avoid UMB conflicts).

### Backend Performance Benchmark (`S3S2MARK.COM`)
```bat
S3S2MARK [/C] [/S] [/V] [/F:N] [/O:file] [/?]
```
Benchmarks the currently configured backend (`savage_ix_s2`, `ct_hiqv`, or `cpu`) across representative DOS resolutions (`160x100`, `256x256` Mode `Q`, `320x200` Mode `13h` & EGA `0Dh`, `320x240` & `360x240` Mode `X`, `640x400` Text `03h`, `640x480` Mode `12h`, and Virtual VBE `640x480 VBE8` / `640x480 VB16`) and scaler modes (`S2-Direct` / `CT_HIQV-Direct` and `ScaleNx` prefilters; `ScaleNx`, `Bilinear`, and `NN` on `cpu`) at `100%` dirty, `20%` dirty, and `0%` idle skip, verifying every frame flip via Ring-0 `front_buf` and restoring the initial video/scaler configuration on exit:
- *(default)* — Print an abbreviated `80x25` screen-fitting summary (`<= 22` lines, `<= 78` chars/line) to `stdout`.
- `/O:file` *(or positional `file`)* — Write the full detailed plain-text report (min/median/max ms, `us` idle table, `0x3DA` trap baseline, and `/S` SIMD table) to `file` (errorlevel `2` on write failure).
- `/C` — Benchmark only the currently enabled scaler configuration without sweeping scaler presets.
- `/S` — Also sweep hardware-supported SIMD tiers (`MMX2` / `MMX` / `Scalar`).
- `/V` — Print the full detailed report to `stdout` instead of the abbreviated summary.
- `/F:N` — Measured frames per workload (`4..120`, default `16`); press `ESC` between workloads to abort cleanly.

---

## 6. Standalone Flat Panel Expansion Utility (`S3FPEXP.COM`)

`S3FPEXP.COM` inspects and configures the S3 Savage hardware **Flat Panel Registers** documented in Section 4 of *S3 Savage4 Registers (RE046-B)* (`SR3D` and `SR54..SR6F`, plus `SR30`/`SR31` status).

Unlike `S3S2SCAL.COM`, `S3FPEXP.COM` talks directly to VGA Sequencer ports (`0x3C4`/`0x3C5`) in real mode or V86 mode, so it **works even when `S3S2SCAL.DLL` and JEMM386 are not installed**. If `S3S2SCAL.DLL` *is* loaded and currently active (`Scaling=ON`), run `S3S2SCAL OFF` first so VGA port traps do not mask extended sequencer indices.

```text
S3FPEXP [command ...] [/F] [/?]
```

| Command / Option | Effect |
| --- | --- |
| `STATUS` *(or no args)* | Show PCI device, `SR31_4` EFP, panel size (`SR61/69`), `SR54..SR57` expansion/centering flags, live `SR58/59` & `SR5A/5B` borders/factors, and `SR3D/5C/5D/5E/5F`. |
| `DUMP` | Show `STATUS` plus raw hex values (`SR30`, `SR31`, `SR3D`, `SR54..SR6F`) and decoded panel timings (`SR60..SR6F`). |
| `ON` | Enable full H & V expansion and centering across all text & graphics modes (`SR54=1F`, `SR55=1F`, `SR56=1F`, `SR57=7F`). |
| `OFF` | Disable H & V expansion while keeping H & V centering on (`SR54=10`, `SR55=1F`, `SR56=10`, `SR57=7F`), matching the BIOS default. |
| `CENTER` | Enable H & V centering and disable H & V expansion (`SR54=10`, `SR56=10`, preserving `SR55`/`SR57`). |
| `NOCENTER` | Disable H & V centering (`HCE=0`, `VCE=0`). |
| `ALT` / `NOALT` | Set or clear both `ATHE` (`SR55_7`) and `ATVE` (`SR57_7`) alternate text expansion bits. |
| `HT:OFF\|125\|FULL`, `HG:OFF\|125\|FULL`, `HEXP:...`, `HCE`/`NOHCE` | Configure horizontal text/graphics expansion (`SR54[3:0]`) and centering (`SR54[4]`). |
| `40C`, `80C`, `640C`, `800C`, `1024C`, `ATHE` *(and `NO...`)* | Toggle per-mode horizontal expansion bits in `SR55`. |
| `VT:OFF\|480\|FULL`, `VG:OFF\|480\|FULL`, `VEXP:...`, `VCE`/`NOVCE` | Configure vertical text/graphics expansion (`SR56[3:0]`) and centering (`SR56[4]`). |
| `350T`, `200T`, `350G`, `200G`, `480G`, `600G`, `768G`, `ATVE` *(and `NO...`)* | Toggle per-mode vertical expansion bits in `SR57`. |
| `HWC`/`NOHWC`, `CLKDLY:0..3`, `PDD:0\|1`, `PCD:0\|1` | Configure `SR3D` output control bits. |
| `FPDEC:0..15`, `FPCRTSC:0..15` | Configure `SR5C[3:0]` display enable and `SR5D[3:0]` sync position control. |
| `SR<hh>=<vv>` | Write hex byte `vv` directly to writable Section 4 register `SRhh` (e.g. `SR54=1F`). |
| `TEST[:03\|50\|12\|13]` | Switch to the target mode (`03h` 80x25, `50` 80x50, `12h` 640x480, `13h` 320x200), apply any staged settings, draw a border/color-bar test pattern with live `SR54..SR5B` readback, and wait for a key. |
| `/F` | Force execution without an S3 Savage4/MX/IX PCI match and allow raw writes to any `SR00..SRFF`. |

### Examples
```bat
S3FPEXP
S3FPEXP DUMP
S3FPEXP ON
S3FPEXP ON ALT TEST:12
S3FPEXP CENTER
S3FPEXP OFF
```

---

## 7. Building from Source

Requires an x86/x86_64 Linux host with GCC (`gcc -m16`), 32-bit GNU binutils (`>= 2.39`, `as --32`, `ld -m elf_i386`, `objcopy`), Python 3, and an `i686-w64-mingw32` cross-compiler:

```bash
make clean && make
# Or with a custom toolchain prefix:
make TOOLCHAIN=/path/to/mingw-prefix
# Or build binaries + release zip & SHA-256 checksum:
make clean && make release
```

Outputs in `build/`:
- `build/S3S2SCAL.DLL` (native PE patched to JLM `PX` format by [`tools/pe2px.py`](../tools/pe2px.py))
- `build/S3S2SCAL.COM`
- `build/S3S2DEMO.COM`
- `build/S3S2TEST.COM`
- `build/S3S2MARK.COM`
- `build/S3FPEXP.COM`
- `build/s3s2scal-<version>.zip` and `.sha256` *(via `make release`)*
