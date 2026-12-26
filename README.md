# c64

A Commodore 64 running on the PlayStation, built on [nugget](https://github.com/pcsx-redux/nugget) and PSYQo.

- `c64/`: the machine. NTSC VIC-II (text, bitmap and multicolour modes, sprites, raster effects a line at a time), both
  CIAs, banking, and the SID. The GPU draws the picture and the SPU plays the sound.
- `m6502bench/`: a 6502 interpreter and a 6502-to-MIPS recompiler, benchmarked on Klaus Dormann's functional test.
- `host/`: the same machine built for the PC. `run` compares what the PlayStation would draw with a cycle-by-cycle VIC-II,
  every frame, and `listen` does the same for the sound with a cycle-by-cycle SID. Both references are written from
  published descriptions of the chips.

`host/` needs GNU make, curl and a C++20 compiler, and nothing for the PlayStation: `make -C host`, then run
`build/run <program>.prg` from inside `host/`. It builds on Linux and Windows. On Windows use a regular Command
Prompt or PowerShell, with Visual Studio's "Desktop development with C++" workload installed, and make from
`winget install ezwinports.make`. A new program for the PC takes a few lines of Makefile, see `mk/host.mk` and
`host/Makefile`. The PlayStation side (`c64/`) has only been built on Linux.

ROMs are the MEGA65 Open ROMs (LGPL-3), and the Dormann test binary is GPL-3. Both are fetched at build time and never
committed here.

```
git clone --recursive https://github.com/ps1dev/c64
cd c64/c64
make EXTRA=-DC64_JIT_ONLY GAME=trex
```

That has [T-Rex 64](https://github.com/maciejmalecki/trex64) by Maciej Malecki (MIT licence) built in, fetched from its
release. It plays from start to end. Without `GAME`, the program looks for `GAME.PRG` in the root of the disc, a machine
code program with a `SYS` line. The Open ROMs' BASIC does not run BASIC programs.

Controls: the pad in port 1 is the joystick in port 2, with cross, circle or start as the fire button.

Missing: the keyboard, the SID's filter, ring modulation, sync and combined waveforms, the disk drive, and undocumented
opcodes.

`EXTRA=-DC64_INTERP` runs the interpreter alone. With neither, the build alternates the two in 300-frame windows after
READY. and prints timings over the TTY. make does not track `EXTRA`, so remove `*.o *.dep` between variants.
