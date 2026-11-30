# S3S2SCAL Potential Improvements

Ideas and design notes for future enhancements to **S3S2SCAL** that have been analyzed against the codebase and hardware behavior but are not yet implemented.

---

## 1. SuperSavage (`0x8C22..0x8C2F`) & Savage4 (`0x8A20..0x8A2F`) Two-BAR Aperture Layout
- `0x8C10..0x8C13` (`Savage/MX` and `Savage/IX`) expose a unified `BAR0` aperture with LFB at `BAR0 + 0x00000000` and New MMIO at `BAR0 + 0x01000000`.
- Extending hardware overlay support to `0x8C22..0x8C2F` (`SuperSavage/MX` and `SuperSavage/IX`, e.g. `0x8C2E`) or desktop `Savage4` (`0x8A20..0x8A2F`) requires handling the two-BAR layout (`BAR0` = 512 KB MMIO at offset `+0`, `BAR1` = LFB) in [`src/hw_savage_s2.c`](../src/hw_savage_s2.c) and verifying Secondary Stream register parity on real SuperSavage silicon.

## 2. High-Resolution (`1400x1050` SXGA+ / `1600x1200` UXGA) & 4 MB Savage/MX-IX Margin
- **4 MB VRAM laptops at `>= 1280x1024`**: A 16bpp Primary surface (`2.50–3.66 MB`) plus two 1 MB Secondary buffers (`4.50–5.66 MB` total) will not fit in 4 MB VRAM (`1280x1024` / `1400x1050` / `1600x1200`). Tightening secondary buffer sizing (`align_up(max_src_pitch * max_src_h, 0x10000)`) or using an 8bpp Primary mode alongside the RGB565 Secondary Stream (matching the verified `ct_hiqv` pattern) needs hardware validation on 4 MB Savage silicon.
- **High pixel-clock FIFO threshold**: `MM81C8 = 2048` is verified at `1024x768` (~65 MHz dot clock) on ThinkPad T22; higher `1400x1050` and `1600x1200` dot clocks should be hardware-verified for zero Secondary Stream FIFO underflow.

## 3. Small-Panel (`640x480` / `800x600`) Savage `1:1`/Downscale & Manual VBE Override
- `savage_set_overlay_rect()` in [`src/hw_savage_s2.c`](../src/hw_savage_s2.c) clamps the 16-bit fractional scale field to `0xFFFF` when `src >= dst` to avoid overflow into bits `19:16`, but `1:1`/downscaled overlay behavior on `640x480` or `800x600` Savage panels has not yet been tested on hardware.
- When docked or CRT-only (`EFP == 0`), an explicit manual VBE mode override flag (e.g. `MODE:xxxx`) could complement `MAXW`/`MAXH` on external monitors.
