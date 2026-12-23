# BlastEm, debug-capable fork

Upstream BlastEm (https://www.retrodev.com/repos/blastem) plus what headless test harnesses and debuggers need;
`sgdkx install` downloads it. Fork changes: public domain (COPYING.fork); BlastEm: GPLv3 (COPYING). `./sync-upstream.sh` replays upstream.

## Test runs (command-line options)

`blastem --help` lists them: `--headless`, `--timeout`, `--script`, `--out`, `--tail`, `--snap-stable`, `--prof-out`,
`--init`, `--sym`, `--ctrl`, `--send`, `--sram`, `--bench`/`--bench-write`, `--odd-check`, `--no-stale-check`. Code: `kit_run.c`. Smoke tests:
`test/kit/run.sh BLASTEM`.

- `--headless`: no window, no GL, SDL's dummy audio driver; the VDP and emulation are as with a hidden window.
- A KDEBUG text exactly `ROMTEST_EXIT n` (0-99) ends a headless run with code n at the end of that frame.
- Exit codes: 0-99 ROM or script `exit`; 100 script failed (parse error, `KIT SCRIPT warn`, `expect`, missing file);
  101 machine froze, or the debugger was entered and its input (stdin) ended (`-b` too); 102 bench out of tolerance; 103 `--odd-check` found any; 124 timeout; 125 usage or I/O error.
- Stale-ROM warning (stderr): a file under `src/ inc/ res/` or the `Makefile` of the ROM's project is newer than the
  ROM. Skipped for `-b` and runs with `BLASTEM_CTRL_SOCK`/`BLASTEM_CTRL_INIT` unless a test-run option is given.
- `--odd-check` reports the 68000's word and long accesses and jumps to odd addresses (an address error on hardware;
  BlastEm goes on) as `KIT ODD` lines, one per PC (format in `kit_prof.h`). Interpreter core only.
- `--bench FILE` compares measurements with a baseline. Measurements: `key=value` integers on KDEBUG lines
  containing `BENCH`, and `KIT PROF` rows as `prof.<name>` (cycles; rows with 0 hits are skipped); a key seen
  repeatedly has several values. Baseline lines are `key expected tolerance [agg]` (`#` comments allowed): tolerance `exact`, `N%` or absolute `N`; `agg` is `median`, `last`, `first`, `min` or `max` (default:
  median without the first value if there are 3 or more, else the last). The table goes to stderr; exit 102 if a
  key is out of tolerance (better or worse), 100 if the baseline is missing or malformed or a key was not
  measured. `--bench-write` rewrites the baseline: a new file gets every key at `1%`; an existing one keeps its
  comments, tolerances and `agg`, and new keys are appended.

## Environment variables

| variable | effect |
|---|---|
| `BLASTEM_CTRL_SOCK=<path>` | bind a Unix-domain control socket: pad input, screenshots, frame scripts, profiler (commands in `ctrl_fifo.c`'s header). Ignored by `--headless` runs: they open a socket only with `--ctrl` |
| `BLASTEM_CTRL_INIT=<file>` | run `<file>`'s control commands after the machine is created, before its first instruction (frame scripts, VRAM hash, profiler, `speed max` from frame 0) |
| `BLASTEM_NO_GUI=1` | errors go to stdout/stderr instead of a modal dialog (not on Windows) |
| `BLASTEM_FREEZE_ACTION=fatal\|ask\|debug\|ignore` | what a machine freeze does; overrides `ui.machine_freeze_action` |
| `BLASTEM_HIDDEN_WINDOW=1` | create the main window hidden (input and screenshots go through the socket) |
| `BLASTEM_GDB_PORT=<port>` | gdb remote over TCP instead of a pipe (`-D`); Windows always uses TCP, port 1234 by default |
| `BLASTEM_FONT=<path>` | UI font instead of the embedded Inter Medium |
| `BLASTEM_MIXED_WIDTH=0\|1\|2` | mixed H32/H40 frames off / nearest / blend (see Notes); overrides `video.mixed_width` |

## Control socket commands (summary)

`pad`, `screenshot`, `burst`, `script` (frame-keyed input and captures), `scriptend hold|run`, `frame`,
`logframes`, `vramhash`, `vramdump`, `ramdump`, `prof bracket|func|lap|count|countdump|clear|log|hits`, `sym`, `hud`, `watchlog`,
`speed max|<percent>`, `pause`, `resume`. Output lines start with `KIT `. Full syntax: the header comments of `ctrl_fifo.c`,
`kit_prof.h` and `kit_script.h`.

## Notes

- `KIT PROF` row N is printed when video frame N ends, after the last bottom-border line shown (NTSC with the
  default overscan: line 231, ~3,500 68K cycles after V-Int); it sums the hits that closed since row N-1, so one row
  can hold two game frames' hits. `prof hits on [<name>...]` prints each hit (`KIT HIT`, format in `kit_prof.h`) with
  its end as a 68K cycle since power-on; `logframes cycles` stamps KDEBUG lines with the same clock. `--sym FILE`
  (or `sym FILE`) loads an ELF's `.symtab` or `nm` output so the addresses of `prof`,
  `hud gamefps`, `hud idle` and `watchlog add` can be names or `name+hex`. A name wins over hex: with a symbol `add`,
  write the address as `0xadd` or `$add`.

- `prof count <start> <end> [<path>]` counts every execution of each instruction address in a range in one run
  (`prof countdump <path>`, or at exit with `<path>`: `<addr>\t<count>` lines). Interpreter core only: releases are
  built with it (`NEW_CORE=1`, x86_64 too); an x86 build without `NEW_CORE=1` gets the JIT, which refuses it. It
  hooks the breakpoint loop that `cpu_dsl.py` generates (`M68K_PC_HOOK`, defined in `m68k_util.c`).
- `scriptend hold` (and `pause`, any `system_request_exit`) stops the 68000 at once, so a hold ends on the exact
  frame: the loops `cpu_dsl.py` generates return when `M68K_SHOULD_RETURN(context)` (`m68k_util.c`) is set.
  Interpreter core only, as the PC hook (also `watchlog`, `ramdump`).
- gdb single step uses the fork's `gdb_m68k_read_long` (`gdb_remote.c`), not upstream's `m68k_read_long`, which
  shifts the low word and puts the breakpoint after `rts`/`rte` at a wrong address.
- Mixed H32/H40 frames (off by default): a frame that switches width mid-frame is shown at the H40 width with its
  H32 lines stretched. `video.mixed_width nearest|blend` in `blastem.cfg`, or `BLASTEM_MIXED_WIDTH`. Test ROM:
  `kit-tests/mixed_width/`.
