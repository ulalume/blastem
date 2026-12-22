#ifndef KIT_PROF_H_
#define KIT_PROF_H_

// Host-side observation helpers: cycle profiling and VRAM/CRAM hashing done in the emulator,
// so they cost the ROM no cycles and cannot perturb the emulated timing:
//
//   * PC-bracket cycle profiler: named [start,end) PC brackets registered as breakpoints;
//     per frame we emit the accumulated 68K cycles and hit count for each bracket.
//   * PC-lap timer: the same table and the same per-frame line, but measuring the interval
//     between consecutive passes of ONE address (a main-loop marker), so no second address
//     has to be recovered from a disassembly.
//   * per-frame VRAM/CRAM/VSRAM hash: an FNV-1a fingerprint of video memory each frame.
//
// Driven over the control socket (see ctrl_fifo.c). No license header, matching the other
// fork-added source files (the fork as a whole is dedicated to the public domain, COPYING.fork).

#include <stdint.h>

struct m68k_context;
struct vdp_context;

// Provide the m68k context used for cycle accounting and breakpoint registration. Null-safe;
// the pointer is remembered the first time a non-null value is supplied.
void kit_prof_set_context(struct m68k_context *m68k);

#define KIT_PROF_MAX_ENDS 8

// Register a named PC bracket: from passing start_addr to passing any of end_addrs (a function
// with two rts, or one that leaves by a tail jmp, has several exits). 68K addresses. Returns 0 on
// success, nonzero on error (no m68k context yet, duplicate name, table full, 0 or too many ends).
uint8_t kit_prof_add_bracket(const char *name, uint32_t start_addr, const uint32_t *end_addrs, uint8_t num_ends);

// Register a named function bracket: from passing entry_addr until that call returns, i.e. until
// the PC reaches the return address that was on the stack at entry with a7 back above it. Covers
// every rts and tail-call jmp exit without listing them. A nested entry (recursion, an interrupt
// calling it) counts inside the outer call. Same table, line format and errors as a bracket.
uint8_t kit_prof_add_func(const char *name, uint32_t entry_addr);

// Register a named PC lap: the 68K cycles between consecutive executions of addr. Reported in the
// same "KIT PROF" line and the same "<name>=<cycles>:<hits>" shape as a bracket, so hits==0 means
// the address was not reached during that video frame (a dropped frame for a once-per-loop marker).
// Shares the bracket table; same error cases and return convention as kit_prof_add_bracket.
uint8_t kit_prof_add_lap(const char *name, uint32_t addr);

// The VDP whose frame numbers prof hits report (ctrl_fifo.c binds it with the m68k context).
void kit_prof_set_vdp(struct vdp_context *vdp);

// prof hits on|off: one line per closed bracket, func or lap hit, printed when it closes:
//   KIT HIT frame=<F> <name> at=<A> cycles=<C> row=<R> end=<E>
// F: the KIT PROF row (frame number) the hit started in; A: 68K cycles from the start of row F to
// the hit's start (-1 in the first row after `prof hits on`, whose start is unknown); C: its length
// in 68K cycles (what the KIT PROF row adds); R: the row that counts it (F, or later when it spans a
// frame boundary); E: the 68K cycle it closed at, counted from power-on (kit_abs_cycle68k, the same
// clock as `logframes cycles`). Off by default; KIT PROF rows are the same with it on or off.
// `prof hits on` turns it on for every bracket (also later ones); kit_prof_hits_only(name) after it
// limits the lines to the named brackets (`prof hits on work vint`).
void kit_prof_set_hits(uint8_t on);
uint8_t kit_prof_hits_only(const char *name);

// 68K cycles since power-on at shared MCLK counter value `mclk` (survives the counter's rebases).
uint64_t kit_abs_cycle68k(uint32_t mclk);

// Load symbols for prof addresses: a 32-bit ELF (.symtab) or `nm` output ("<hex> <type> <name>"
// lines). Prints "KIT SYM file=<path> symbols=<n>". Returns 0 on success.
uint8_t kit_sym_load(const char *path);

// Parse an address of prof, hud or watchlog: hex (optional 0x or $), or with symbols loaded a name or name+hex. A token
// that starts with a letter is looked up first, then read as hex:
// with a symbol "add" loaded, add is that symbol and 0xadd or $add the address. Returns 0 on success, else warns.
uint8_t kit_addr_parse(const char *tok, uint32_t *out);

// Remove every bracket (and its breakpoints) and reset per-frame accumulation state.
void kit_prof_clear(void);

// Enable/disable per-frame "KIT PROF" emission (default off; registering brackets does not print).
// Row N is printed when the VDP finishes output frame N, after the last bottom-border line it shows
// (advance_output_line, vdp.c): NTSC V28 with the default overscan (bottom 1) that is line 224 + 7,
// ~3,500 68K cycles after V-Int starts; a config that crops the border moves it. It sums every hit
// that closed since row N-1 was printed.
void kit_prof_set_log(uint8_t on);

// Enable/disable per-frame "KIT VHASH" emission (default off).
void kit_prof_set_vramhash(uint8_t on);

// Per-frame hook, called from vdp_update_per_frame_debug(). Emits the enabled lines and rolls
// over the per-frame accumulators. Guards against being called twice for the same frame.
void kit_prof_frame(struct vdp_context *vdp);

// Cycle-rebase hook, called from the genesis.c sync sites immediately where the shared MCLK
// cycle counter has "deduction" subtracted from it. Re-aligns any saved absolute cycle snapshots
// (per-frame anchor + live bracket starts + HUD idle/window snapshots) so measurements spanning a
// rebase stay correct.
void kit_prof_rebase(uint32_t deduction);

// ---------------------------------------------------------------------------
// FEATURE A: HUD (Game FPS + CPU%) -- see PATCHES.md.
// Driven over the control socket ("hud ..."). All measurement is host-side: PC sampling and
// breakpoints never change the emulated cycle counter, so enabling the HUD cannot perturb output.
// ---------------------------------------------------------------------------

// Master switch. kit_hud_on() defaults idle accounting to auto-discovery when no idle mode was
// explicitly chosen. kit_hud_off() clears the HUD title suffix and removes the idle/marker breakpoints.
void kit_hud_on(void);
void kit_hud_off(void);

// Optional exact game-frame marker: a PC executed exactly once per main-loop iteration (`hud gamefps <addr>`
// takes a symbol name too and answers "KIT HUD gamefps=<hex>"). Pass 0 to
// clear the marker (fall back to the gap heuristic).
void kit_hud_set_gamefps(uint32_t addr);

// Idle-loop address selection. Manual pins one address; auto continuously PC-samples and re-arms.
void kit_hud_set_idle_manual(uint32_t addr);
void kit_hud_set_idle_auto(void);

// Obsolete (the spin-frame heuristic needs no threshold); accepted and ignored with a warning.
void kit_hud_set_fpsgap(uint32_t cycles68k);

// Once-per-scanline hook (vdp.c advance_output_line): rotating-line PC sampling for the auto
// idle detector — time-weighted, unlike frame-push-moment sampling which lands in the vint
// handler. Cheap early-outs when the HUD/auto mode is off.
void kit_prof_scanline(struct vdp_context *vdp);

// Current HUD title suffix ("Game 8.5 fps / CPU 92%"), or "" when the HUD is off. Read from the
// SDL render thread at the caption-refresh site.
const char *kit_prof_hud_text(void);

// ---------------------------------------------------------------------------
// FEATURE B: watchlog (cycle-stamped RAM write logging) -- NEW_CORE interpreter only.
// ---------------------------------------------------------------------------

// Number of armed watchpoints. Read directly (cheap guard) by the interpreter write path in
// m68k_util.c: `if (kit_watch_count) kit_watch_check(...)`. Zero when nothing is watched.
extern uint32_t kit_watch_count;

// Add/remove watched byte addresses (up to 8). kit_watch_check() is the write-path hook: it emits a
// KIT WATCH line when [addr, addr+size) covers any watched byte.
void kit_watch_add(uint32_t addr);
void kit_watch_clear(void);
// "watchlog stack <n>": after each KIT WATCH line, "KIT WATCHSTACK sp=<a7> +<off>:<long> ..." lists up to
// <n> (0 = off, max 256) longwords from a7 to the top of work RAM that look like return addresses (even,
// 0x200-0x3FFFFF), so the call chain of the write can be read back. "watchlog clear" turns it off too.
void kit_watch_set_stack(uint32_t longs);
void kit_watch_check(struct m68k_context *context, uint32_t addr, uint32_t val, uint8_t size);

// ---------------------------------------------------------------------------
// FEATURE C: vramdump (one-shot binary VRAM/CRAM/VSRAM/regs snapshot).
// ---------------------------------------------------------------------------

// Arm a one-shot dump: at the next frame boundary (see kit_prof_frame), write a KITVDMP1 binary
// snapshot to <path> (see the format comment above kit_prof_do_vramdump() in kit_prof.c) and emit
// "KIT VDUMP frame=<N> file=<path>". Async: this call only records the request and returns
// immediately; the file appears within a frame. A null/empty path cancels any pending dump. A
// second call before the pending dump is serviced replaces the path (only the latest one fires).
// Zero cost when never called: kit_prof_frame's pending check is a single null-pointer test.
void kit_prof_request_vramdump(const char *path);

// ---------------------------------------------------------------------------
// FEATURE C2: ramdump (one-shot binary 68K work RAM + register snapshot) -- NEW_CORE interpreter only.
// ---------------------------------------------------------------------------

// Queue a dump like kit_prof_request_vramdump (same frame boundary, up to 8 per frame): a KITRDMP1
// file (format above kit_prof_do_ramdump() in kit_prof.c) and "KIT RDUMP frame=<N> file=<path>".
void kit_prof_request_ramdump(const char *path);

// ---------------------------------------------------------------------------
// FEATURE D: prof count (per-instruction execution counts) -- NEW_CORE interpreter only.
// ---------------------------------------------------------------------------
//
//   prof count <start_hex> <end_hex> [<path>]
//       Count how many times each instruction address in [start, end) is executed, from now on,
//       in one run. Re-arming resets the counts. With <path>, the counts are also written there
//       when blastem exits (run_live.sh --kill, window close).
//   prof countdump <path>
//       Write the counts now. Paused at `scriptend hold`, that is a fixed frame.
//   prof count off   /   prof clear
//       Stop counting and free the table (`prof clear` resets the whole profiler).
//
// Dump format: one header line, then one line per address executed at least once, ascending:
//   # KIT COUNT start=<hex> end=<hex> frame=<N>
//   <addr_hex>\t<count>
// An address not listed was not executed (or is not an instruction start). Prints
// "KIT COUNT frame=<N> file=<path> addrs=<lines> total=<sum of counts>".
//
// Cost: while armed, the interpreter runs its breakpoint loop (as with any `prof bracket`) plus
// one compare and one increment per instruction. Memory: one 64-bit counter per 16-bit word of the
// range (a 4 MB ROM: 16 MB). Counting never writes emulator state, so the emulated run is the same
// with it on or off. The x86 JIT core (x86_64 / i686 builds) has no per-instruction loop: there the
// command is refused with a warning.

// Read by the interpreter loop (m68k_util.c / cpu_dsl.py): the counted range, its length in bytes
// (0 = off), and one 64-bit counter per 16-bit word.
extern uint32_t kit_count_start;
extern uint32_t kit_count_len;
extern uint64_t *kit_count_tab;

static inline void kit_count_pc(uint32_t pc)
{
	uint32_t off = pc - kit_count_start;
	if (off < kit_count_len) {
		kit_count_tab[off >> 1]++;
	}
}

// Arm counting over [start, end) (resets the counts). path: write at exit too (NULL: don't).
// Returns 0 on success, nonzero on error (empty or too large range, JIT build, out of memory).
uint8_t kit_count_arm(uint32_t start, uint32_t end, const char *path);
void kit_count_off(void);
// Write the counts to path now. Returns 0 on success.
uint8_t kit_count_dump(const char *path);

// ---------------------------------------------------------------------------
// FEATURE E: odd-address check (--odd-check) -- NEW_CORE interpreter only.
// ---------------------------------------------------------------------------
//
// A 68000 takes an address error on a word or long access to an odd address; this emulator goes on (bit 0
// is ignored, or the bytes land misplaced). The check reports such accesses of the main 68000 (not the
// debugger's, DMA's or the Z80's):
//   KIT ODD frame=<F> pc=<PC> addr=<A> size=16|32 read|write|fetch [<symbol>+<hex>]
// one line per distinct instruction, for its first odd access; "fetch" is a jump to an odd address, with
// the PC of the jump. While the PC itself is odd nothing more is reported (a real 68000 would have stopped
// at the jump). An interrupt's stack and vector accesses count to the instruction before it.
// At the end: "KIT ODD total pcs=<distinct PCs> accesses=<instruction executions with an odd access>".

// The checked 68K, NULL when off. Read by the interpreter's PC hook (m68k_util.c).
extern struct m68k_context *kit_odd_m68k;
// Before each instruction of kit_odd_m68k: its address and opcode.
void kit_odd_step(uint32_t pc, uint16_t opcode);
// Start checking the context of kit_prof_set_context. Nonzero: no Genesis 68K, or an x86 JIT build.
uint8_t kit_odd_arm(void);
// Print the total line (once) and return the number of distinct PCs; 0 when off.
uint32_t kit_odd_finish(void);

// Print one "KIT ..." line on the same stream as the KDEBUG output in vdp.c, or to kit_line_file
// when set (--prof-out). kit_line_tap, when set, sees every line first (--bench, exit codes).
void kit_emit_line(const char *line);
#include <stdio.h>
extern FILE *kit_line_file;
extern void (*kit_line_tap)(const char *line);

#endif //KIT_PROF_H_
