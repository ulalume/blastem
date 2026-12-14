# BlastEm, debug-capable fork

This fork (github.com/ulalume/blastem) is upstream BlastEm (https://www.retrodev.com/repos/blastem, Mercurial) plus
what headless test harnesses and debuggers need. It is what `sgdkx install` downloads. Fork changes are public
domain (COPYING.fork); BlastEm is GPLv3 (COPYING). Upstream changesets are replayed one by one with
`./sync-upstream.sh`; the last sync point is the latest `sync: upstream blastem @<node>` merge.

## Test runs (command-line options)

`blastem --help` lists them: `--headless`, `--timeout`, `--script`, `--out`, `--tail`, `--snap-stable`, `--prof-out`,
`--init`, `--ctrl`, `--send`, `--sram`, `--bench`/`--bench-write`, `--no-stale-check`. Without them the binary behaves
as before (env vars, socket commands, `KIT` lines, `-b`). Code: `kit_run.c`; smoke tests: `test/kit/run.sh BLASTEM`.

- `--headless` keeps the VDP on the windowed code path; only the SDL layer changes (`render_sdl.c`: no window, no GL,
  SDL's dummy audio driver, frames in `texture_buf` as in the GL path). Emulation is the same as a hidden window.
- A KDEBUG text exactly `ROMTEST_EXIT n` (0-99) ends a headless run with code n at the end of that frame.
- Exit codes: 0-99 ROM or script `exit`; 100 script failed (parse error, `KIT SCRIPT warn`, `expect`, missing file);
  101 machine froze; 102 bench out of tolerance; 124 timeout; 125 usage or I/O error.
- Stale-ROM warning (stderr): a file under `src/ inc/ res/` or the `Makefile` of the ROM's project is newer than the
  ROM. Skipped for `-b` and runs with `BLASTEM_CTRL_SOCK`/`BLASTEM_CTRL_INIT` unless a test-run option is given.
- `--bench`: genesis-kit `bench_gate.sh` format and aggregation; `KIT PROF` rows count as `prof.<name>` (hits >= 1).

## Environment variables

| variable | effect |
|---|---|
| `BLASTEM_CTRL_SOCK=<path>` | bind a Unix-domain control socket: pad input, screenshots, frame scripts, profiler (commands in `ctrl_fifo.c`'s header) |
| `BLASTEM_CTRL_INIT=<file>` | run `<file>`'s control commands after the machine is created, before its first instruction (frame scripts, VRAM hash, profiler, `speed max` from frame 0) |
| `BLASTEM_NO_GUI=1` | errors go to stdout/stderr instead of a modal dialog (not on Windows) |
| `BLASTEM_FREEZE_ACTION=fatal\|ask\|debug\|ignore` | what a machine freeze does; overrides `ui.machine_freeze_action` |
| `BLASTEM_HIDDEN_WINDOW=1` | create the main window hidden (input and screenshots go through the socket) |
| `BLASTEM_GDB_PORT=<port>` | gdb remote over TCP instead of a pipe (`-D`); Windows always uses TCP, port 1234 by default |
| `BLASTEM_FONT=<path>` | UI font instead of the embedded Inter Medium |
| `BLASTEM_MIXED_WIDTH=0\|1\|2` | mixed H32/H40 frames off / nearest / blend (see Notes); overrides `video.mixed_width` |

## Control socket commands (summary)

`pad`, `screenshot`, `burst`, `script` (frame-keyed input and captures), `scriptend hold|run`, `frame`,
`logframes`, `vramhash`, `vramdump`, `prof bracket|func|lap|count|countdump|clear|log`, `hud`, `watchlog`,
`speed max|<percent>`, `pause`, `resume`. Output lines start with `KIT `. Full syntax: the header comments of `ctrl_fifo.c`,
`kit_prof.h` and `kit_script.h`.

## Notes

- `prof count <start> <end> [<path>]` counts every execution of each instruction address in a range in one run
  (`prof countdump <path>`, or at exit with `<path>`: `<addr>\t<count>` lines). Interpreter core only: every release is
  built with it (`NEW_CORE=1`, x86_64 too); an x86 build without `NEW_CORE=1` gets the JIT, which refuses it. It
  hooks the breakpoint loop that `cpu_dsl.py` generates (`M68K_PC_HOOK`, defined in `m68k_util.c`), so an upstream
  change to that loop needs the hook kept.

- `scriptend hold` (and `pause`, any `system_request_exit`) stops the 68000 at once: the loops `cpu_dsl.py`
  generates return when `M68K_SHOULD_RETURN(context)` (`m68k_util.c`: `should_return`) is set. Before, the
  interpreter ran on to the target cycle `m68k_execute` was entered with, which goes stale and large in long runs
  (Jazz lockstep: a hold at frame 8000 stopped at 8108-8133, at 12494 at 12621); the hold line was printed but the
  run went on. Interpreter core only, as the PC hook (also `watchlog`).

- gdb single step keeps the fork's `gdb_m68k_read_long` (`gdb_remote.c`): upstream's `m68k_read_long`
  (8f6ab0bbeae1) also shifts the low word, which puts the breakpoint after `rts`/`rte` at a wrong address.
- Mixed H32/H40 frames (off by default): a frame that switches width mid-frame is shown at the H40 width with its
  H32 lines stretched. `video.mixed_width nearest|blend` in `blastem.cfg`, or `BLASTEM_MIXED_WIDTH`. Test ROM:
  `kit-tests/mixed_width/`.
