# Doom on a UniCam CI CAM (ARM7TDMI, bare metal)

A bare-metal port of [doomgeneric](https://github.com/ozkl/doomgeneric) to a
**UniCam** DVB Common Interface (PCMCIA EN 50221) module: an **ARM7TDMI** core
(~88.5 MHz, no MMU, no cache) with **8 MiB SDRAM** and small internal fast SRAM
windows. Doom runs directly on the CAM's CPU out of RAM, streaming compressed
video frames and 8 kHz mono PCM audio over the PCMCIA link to an X11/ALSA
viewer on the Linux host.

## Media

![UniCam CI CAM front](media/unicam-front.jpg)
![UniCam CI CAM back](media/unicam-back.jpg)

*Target hardware: UniCam PC Card CI CAM (5 V, hardware rev 1.0).*

![Doom E1M1 running on UniCam CAM](media/doom-e1m1.png)

*E1M1 in split-HUD mode: 240x126 3D viewport + native 320x32 status bar rendered on the CAM, upscaled 1.5x (480x300) with SWAR bilinear filtering on the host.*

![Doom title screen on UniCam CAM](media/doom-title.png)

*Shareware DOOM1 title screen streamed over PCMCIA.*

* **[media/doom-gameplay.mp4](media/doom-gameplay.mp4)** — live gameplay capture running off the UniCam CAM with music and sound effects.

Two properties worth noting:

* **RAM-only execution.** Doom uploads exclusively into SDRAM; running Doom
  does not touch the CAM's flash, and power-cycling returns the module to its
  installed firmware.
* **Music + 8-channel sound effects.** Live 8 kHz `S16_LE` mono PCM audio mixed
  by an FM synthesizer for Doom `.mus` music (`port/mus_synth.c`) and an 8-channel
  DMX lump mixer (`sfx_start_dmx`), played on the host via `aplay`.

## Major steps

1. **Taking over the CPU (`loader/stage2_loader.s`)** — The prerequisite
   `Sparta 5.77a` firmware exposes memory read/write/jump commands over the CI
   link, which are used to upload a compact 468-byte ARM stage-2 loader into RAM.
   On entry the loader masks IRQ/FIQ in `SVC` mode, silences timers and interrupt
   controllers, and exposes fast bulk `LOAD` / `EXEC` / `PEEK` commands over the
   255-byte PCMCIA FIFO. Keeping `stage2_loader` pinned at the top of SDRAM lets
   `_exit()` / `F12` return cleanly for `--warm` reloads without repeating a
   PCMCIA socket reset.
2. **Bare-metal Doom port & optimization (`port/`, `patches/`)** — Uses a
   static 8 MiB SDRAM layout (`port/link.ld`: Doom image, 2 MiB Zone heap,
   Newlib heap, stack, and the resident IWAD), a zero-copy RAM WAD reader
   (`port/w_file_memory.c`), ARM7TDMI `smull` fixed-point math (`m_fixed.h`), and
   a split-resolution renderer (`240x126` 3D view + full `320x32` status bar by
   default, switchable at runtime with `F11`). Because the chip has no cache,
   hot rendering drawers (`R_DrawColumn`, `R_DrawSpan`) and the audio FM/sine
   tables are relocated at startup (`port/start.s`) into the chip's small fast
   internal SRAM windows.
3. **PCMCIA host viewer & upscaler (`host/doom_x11.c`)** — Talks to
   `/dev/unicam_fast` using `UF_IOC_STREAM_READ` / `UF_IOC_STREAM_WRITE`.
   Decodes word-aligned XOR-delta PackBits-RLE frames (`port/doom_proto.h`),
   renders the split `240x126` + `320x32` HUD buffer, and scales to `480x300`
   (`1.5x` default) using SWAR separable bilinear interpolation (`F8` toggles
   bilinear/nearest) while forwarding X11 keyboard events back to the CAM.
4. **Audio synthesis (`port/mus_synth.c`, `port/i_sound.c`)** — Connects Doom's
   `I_StartSound` (8 DMX PCM channels resampled to 8 kHz) and `I_PlaySong`
   (140 Hz `.mus` sequencer driving 4-voice FM instruments + drums), paced
   against host timestamps (`F9` toggles mute).

## Prerequisites

* **Modified `Sparta 5.77a` CAM firmware (not included):** requires CI debug
  commands for memory read, write, and jump so the host can load and start
  `stage2_loader.bin` in RAM.
* **Custom serial firmware flasher (not included):** used separately to flash
  images such as `Sparta 5.77a` over the CAM's serial loader interface (this
  tool was developed separately and is omitted from this repository).
* **Custom `unicam_fast` Linux PCMCIA kernel module (not included):** exposes
  `/dev/unicam_fast` with low-latency EN 50221 framing and bulk PCMCIA FIFO
  streaming (`UF_IOC_STREAM_READ` / `UF_IOC_STREAM_WRITE`). This driver was
  developed separately and is omitted here.
* **Upstream `doomgeneric` (not included):** referenced at commit
  `e257a09527062bfb986b6e5e0780839b6cbd5b71` and patched at build time via
  `patches/doomgeneric-unicam.patch`.
* **Doom IWAD (not included):** supply your own shareware `DOOM1.WAD` or
  compatible WAD.
* **Toolchains & host packages:** `arm-none-eabi-gcc`, `arm-none-eabi-objcopy`,
  `arm-none-eabi-size`, `gcc`, `make`, `patch`, X11 headers (`libx11-dev`), and
  `aplay` (`alsa-utils`).

### Notes on the kernel module & flasher prerequisites

* **Serial firmware flasher:** Standard vendor tools target Windows USB-serial
  drivers. A standalone Linux serial flasher for updating CAM firmware images
  over the serial programmer interface was developed separately (omitted here).
* **Low-latency `unicam_fast` module:** Linux's stock `dvb_ca_en50221` stack polls
  PCMCIA CAM status roughly every ~100 ms, capping throughput below what is
  needed to upload a multi-megabyte WAD and stream interactive video and audio.
  A dedicated lightweight PCMCIA driver (`unicam_fast`) using tight status
  polling and bulk FIFO transfers was therefore developed separately to saturate
  the hardware link.

## Repository layout

| path | what |
|---|---|
| `build.sh` | Applies `patches/doomgeneric-unicam.patch` onto upstream `doomgeneric` in `build/src/` and cross-builds `stage2_loader.bin` + `doom.bin` |
| `loader/` | Stage-2 bare-metal RAM loader (`stage2_loader.s`) |
| `port/` | UniCam hardware backend (`doomgeneric_unicam.c`, `mus_synth.c`, `i_sound.c`, `link.ld`, `start.s`, `syscalls.c`, `w_file_memory.c`, `doom_proto.h`) |
| `patches/` | Unified patch against `ozkl/doomgeneric` commit `e257a09` (`doomgeneric-unicam.patch`) |
| `host/` | Linux X11 + ALSA PCMCIA viewer (`doom_x11.c`, `Makefile`, `run_doom.sh`) |
| `media/` | Hardware photos (`unicam-front.jpg`, `unicam-back.jpg`), gameplay video (`doom-gameplay.mp4`), and screenshots (`doom-e1m1.png`, `doom-title.png`) |

## Building

This repository contains zero third-party source code. Fetch upstream
[ozkl/doomgeneric](https://github.com/ozkl/doomgeneric) at commit
**`e257a09527062bfb986b6e5e0780839b6cbd5b71`** (for example into
`private/upstream/doomgeneric`, ignored by `.gitignore`, or anywhere else via
`SRC_DIR`):

```sh
git clone https://github.com/ozkl/doomgeneric private/upstream/doomgeneric
git -C private/upstream/doomgeneric checkout e257a09527062bfb986b6e5e0780839b6cbd5b71
```

Build the CAM firmware (`build/stage2_loader.bin`, `build/doom.bin`) and host
viewer (`host/doom_x11`):

```sh
bash build.sh
make -C host
```

You can override `SRC_DIR=/path/to/doomgeneric/doomgeneric` or
`OUT_DIR=/custom/build` when invoking `build.sh`.

## Running

Ensure the CAM runs `Sparta 5.77a` (with RAM read/write/jump commands) and the
`unicam_fast` kernel module is loaded (`/dev/unicam_fast`). Place your own IWAD
at `wad/doom1.wad` (gitignored) and run:

```sh
./host/run_doom.sh                 # resets PCMCIA socket, loads stage2 + WAD + doom.bin
./host/run_doom.sh --warm          # reloads doom.bin over stage2 without PCMCIA reset (WAD stays in RAM)
./host/doom_x11 --no-load          # reconnects to an already-running CAM instance
```

Useful `doom_x11` options: `--wad /path/to/DOOM1.WAD`, `--scale 1.5`,
`--bilinear` / `--nearest`, `--no-audio`, `--audio-dev hw:0,0`,
`--audio-wav out.wav`, `--headless N`, `--ppm frame.ppm`.

### Controls

| key | action |
|---|---|
| Arrows / `WASD` | Move / turn |
| `Ctrl` | Fire |
| `Space` / `E` | Use / open |
| `Shift` | Run |
| `,` / `.` | Strafe left / right |
| `Tab` | Automap |
| `F5` | Toggle engine detail (high / low) |
| `F8` | Toggle host bilinear / nearest upscaling |
| `F9` | Toggle audio mute |
| `F11` | Cycle CAM resolution (`240x126+HUD` -> `320x200` -> `160x100`) |
| `F12` | Return CAM to `stage2_loader` (`--warm` reload) |

## References & licence

* [ozkl/doomgeneric](https://github.com/ozkl/doomgeneric) — upstream Doom source
  port (GPLv2, not included; patched at build time from `patches/`).
* All UniCam port, loader, patch, and host code in this repository is licensed
  under **GPLv2**.
