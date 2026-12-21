# AGENTS.md

Instructions for anyone, human or agent, changing opera-libretro, the
3DO core. Read the section that covers the code you touch before
touching it.

## Ground rules

- **C89 for new code.** A new source file is C89 that MSVC compiles:
  `/* */` comments, declarations at the top of a block.
- **No locks, no sleeps.** Threads hand work over through retro_atomic,
  SPSC rings and eventcount park/wake. No mutex, no spinning, no sleep
  or wall-clock poll: a thread waits on a real event.
- **Zero-copy.** Content is read in place where it already is - a
  mapping, a decoder's buffer - and lent rather than copied. Every copy
  on a data path is one to remove.
- **Nothing allocated during play.** Buffers are sized and allocated at
  load or on a resolution change, never per frame.
- **Self-contained build.** The core builds from this tree with no
  system development packages; what it needs is in the tree.
- **Every fix ships with its test**, which fails on the broken code and
  passes on the fix.
- **Both toolchains.** A change is built on Linux and cross-compiled for
  Windows with mingw-w64 before it goes in.

## libretro-common: RetroArch first

`libretro-common/` is a copy of RetroArch's `libretro-common/`
(https://github.com/libretro/RetroArch), file for file. No file there is
ever edited in this core.

- **Upstream first.** Anything the core needs changed in libretro-common
  (a fix, a new function, a new mode of an existing one) is made in
  RetroArch's `libretro-common/` first, as a patch against RetroArch,
  with its test under `libretro-common/samples/`. Once RetroArch has it,
  the core takes it by a resync. A core adaptation that is not a
  libretro-common change goes in the core's own files.
- **A resync is a copy, never a merge.** Every file here that RetroArch
  has is replaced by RetroArch's, so a change made only here is deleted
  by the next resync. Before one, compare the two: anything this copy has
  that RetroArch's lacks goes upstream first.
- **Bring in what the new files need.** A synced file that now needs
  another (a new source, a new header) brings it along, and the new
  source is added to every build that lists its neighbour: the
  Makefiles, the Android and CMake builds, the test scripts.
- **Follow moved declarations.** Where a function moved to another
  header, every call site includes the new one. A clean build of the
  core has no implicit-declaration warning: GCC 14 makes it an error, and
  older compilers cut the returned pointer to an int.

## Tests

`make tests` (or `sh tests/run`) runs every suite below. They build
native binaries under ASan and UBSan, so they run on a Linux host only.

- `sh tests/chd/run` - every sector of a CHD made with each CD codec
  (zstd, LZMA, zlib, FLAC) against the CUE it came from, under ASan and
  UBSan, without a frontend VFS and behind a frontend VFS of v7, v6 and
  v3 (v7 has to lend every hunk from its mapping). Needs `chdman` and
  `python3`.
- `sh tests/madam/run` - cels drawn through the CEL engine's CCB path
  under ASan and UBSan: with ACW or ACCW alone, source pixels that face
  the disabled way draw nothing, and a cel that faces away everywhere is
  culled whole.
- `sh tests/libretro/run` - loads `opera_libretro.so` the way a frontend
  does, drives the extended disk control interface (image list, tray
  state, swaps, removal, M3U, save-state and NVRAM preservation), and
  checks that CPU, RAM and NVRAM survive a swap. Needs `python3`; CHD
  checks run when `chdman` is on PATH.
- `sh tests/cdrom/run` - drives the emulated 3DO CD-ROM device through
  READ_DATA, swaps between CUE/BIN and CHD media with different data and
  TOC, and compares what the drive returns with the image on disc. Needs
  `python3`; CHD checks run when `chdman` is on PATH.
- `sh tests/product_swap/run` - builds a copy of the tree as a test core,
  swaps through the real Disk Control callbacks, reads sectors through
  the emulated drive and compares them with the discs read directly. It
  also injects a fault and requires exactly that assertion to fail. Needs
  `python3`, `tar`, `timeout` and `nproc`; CHD checks need `chdman`.

## Builds

One build at a time per worktree. The Makefile keeps the last compiler and
flag set in `.build-config` and drops the objects when it changes, so a
switch between a release and a sanitizer build cannot mix them; but two
`make` processes in the same tree are not supported, whatever their
settings. A suite that needs a second configuration (`tests/product_swap`)
builds a copy of the tree under `TMPDIR` instead. `make -n` has no side
effects.
