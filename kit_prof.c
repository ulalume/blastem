// See kit_prof.h. Host-side (zero-ROM-cost) profiling + video-memory hashing for the
// host-side test harness. Because BlastEm is cycle-deterministic, everything here observes
// emulator state without ever writing it back, so it cannot change emulated results.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kit_prof.h"
#include "vdp.h"
#include "util.h"
#include "terminal.h"
#ifdef NEW_CORE
#include "m68k.h"
#else
#include "m68k_core.h"
#endif
#include "system.h"
#include "blastem.h"
#include "genesis.h"

#define KIT_PROF_MAX_BRACKETS 8
#define KIT_PROF_NAME_LEN     32

typedef struct {
	char     name[KIT_PROF_NAME_LEN];
	uint32_t start_addr;
	uint32_t end_addrs[KIT_PROF_MAX_ENDS];   // bracket: any of these closes it
	uint32_t start_cycle;   // MCLK snapshot at last entry (absolute, rebase-adjusted)
	uint32_t accum_mclk;    // MCLK accumulated this frame
	uint32_t hits;          // completed brackets this frame
	uint32_t entry_sp;      // func: a7 at entry (points at the return address)
	uint32_t ret_addr;      // func: return address of the open call (breakpoint armed while active)
	uint32_t hit_frame;     // prof hits: row the open hit started in
	int32_t  hit_at;        // prof hits: 68K cycles from that row's start to the hit's start (-1: unknown)
	uint8_t  hit_sel;       // prof hits <names>: this bracket is one of them
	uint8_t  num_ends;
	uint8_t  in_use;
	uint8_t  active;        // bracket: currently inside [start,end). lap: a previous pass is held
	uint8_t  is_lap;        // measure addr->addr intervals instead of [start,end)
	uint8_t  is_func;       // from the entry until that call returns (any rts, tail jmp, ...)
} kit_bracket;

static kit_bracket brackets[KIT_PROF_MAX_BRACKETS];
static uint8_t     num_brackets;
static uint8_t     prof_log_enabled;
static uint8_t     prof_hits_enabled;
static uint8_t     prof_hits_filter;   // prof hits on <names>: only brackets with hit_sel
static uint8_t     vramhash_enabled;

static struct m68k_context *prof_m68k;
static struct vdp_context  *prof_vdp;

// prof hits: absolute MCLK cycle where the current KIT PROF row began (rebased like the others)
static uint32_t row_start_cycle;
static uint8_t  have_row_start;
// MCLK cycles taken off the shared counter by every rebase so far: rebase_total + cycles is monotonic
static uint64_t rebase_total;

// Per-frame total anchor: absolute MCLK cycle at the previous frame emission.
static uint32_t last_frame_cycle;
static uint8_t  have_last_frame_cycle;

// Dedup guard: vdp_update_per_frame_debug() is reached from two call sites; a given frame
// number must only be emitted once.
static uint32_t kit_last_frame = 0xFFFFFFFFu;

// Most-recently processed frame number, tagged onto KIT WATCH / KIT HUD lines. Updated once per
// deduped frame; RAM writes inside frame N are attributed to the boundary number seen at N's start.
static uint32_t kit_cur_frame;

// ---- FEATURE A: HUD state --------------------------------------------------
#define HUD_WINDOW_FRAMES 60   // rollup cadence (== 1s on NTSC)
#define HUD_CALIB_FRAMES  120  // PC-sampling calibration window (~2s on NTSC)
#define HUD_HIST_SIZE     16   // distinct sampled addresses tracked per calibration window
#define HUD_CLUSTER_RADIUS 32  // bytes: samples this close count as one wait loop (loops are tiny)
#define HUD_IDLE_GAP_68K  256  // <= this many 68K cycles between idle hits == one loop iteration

static uint8_t  hud_enabled;
static uint8_t  hud_idle_auto = 1;  // 1 = auto-discover idle loop, 0 = manual/pinned. Default: auto.

static uint32_t hud_idle_addr;      // armed idle breakpoint address (valid when hud_idle_armed)
static uint8_t  hud_idle_armed;     // an idle breakpoint is currently installed
static uint8_t  hud_auto_calibrated;// at least one auto calibration window has completed

static uint32_t hud_marker_addr;    // armed game-frame marker address (valid when hud_marker_armed)
static uint8_t  hud_marker_armed;

// GAP-method idle accounting. last_idle_hit is an absolute MCLK snapshot -> rebased.
static uint32_t last_idle_hit;
static uint8_t  have_last_idle_hit;
static uint32_t idle_accum;          // MCLK spent looping in the idle address this window
static uint32_t heuristic_frame_count; // spin-frames this window (no-marker FPS fallback):
                                       // a frame counts once if the idle loop actually SPUN
                                       // (>=1 small-gap iteration) during it. A 60fps game spins
                                       // every vblank period -> 60; a 3-vblank game spins in 1 of
                                       // 3 -> 20. Threshold-free.
static uint8_t  idle_spun_this_frame;
static uint32_t marker_hits;         // marker breakpoint hits this window

static uint32_t idle_gap_max_mclk;   // HUD_IDLE_GAP_68K * divider (MCLK, precomputed)

// Tier-3 Game-FPS fallback: VRAM-change rate. Used ONLY when there is neither a marker nor an
// armed idle loop (i.e. a game that never waits, like a heavy renderer at CPU 100%) — for such a
// game "the screen changed" ≈ "a frame was rendered". Games that DO wait are handled by the
// spin-frame tier first (a paused game waits, so that tier answers).
// Limit: CPU-100% + genuinely static output reads low (hence the ~ prefix).
static uint32_t vchange_prev_hash;
static uint8_t  have_vchange_prev;
static uint32_t vchange_count; // VRAM/CRAM/VSRAM changes seen this window

// Rotating-scanline PC sampling (auto idle detection). Sampling at the frame-push moment is
// systematically biased INTO the vint handler (the push happens a few lines after vint while the
// handler is still running — observed: an idle menu "detected" JOY_update). Instead we sample once
// per frame on a rotating target line (89 is coprime with 224, so 224 frames cover every line),
// which time-weights the samples across the whole frame.
static uint16_t hud_target_line;
static uint32_t line_sampled_frame = 0xFFFFFFFFu;

static uint32_t hud_window_start_cycle; // absolute MCLK at window start -> rebased
static uint8_t  have_window_start;
static uint32_t hud_window_frames;      // frames elapsed in the current rollup window

// Continuous auto-calibration histogram (plain arrays, no allocation).
static uint32_t hist_addr[HUD_HIST_SIZE];
static uint32_t hist_cnt[HUD_HIST_SIZE];
static uint8_t  hist_used;
static uint32_t hist_total;
static uint32_t hud_calib_frames;

static char hud_text[96];   // title suffix, kept in sync at each window rollup

// ---- FEATURE B: watchlog state ---------------------------------------------
#define KIT_WATCH_MAX       8
#define KIT_WATCH_FRAME_CAP 64  // max KIT WATCH lines emitted per frame before suppression

uint32_t        kit_watch_count;   // exported: cheap guard read by the interpreter write path
static uint32_t kit_watch_addr[KIT_WATCH_MAX];
static uint32_t kit_watch_emitted;    // lines emitted this frame
static uint32_t kit_watch_suppressed; // lines suppressed this frame (over cap)

static uint32_t clock_divider(void)
{
	if (prof_m68k && prof_m68k->opts && prof_m68k->opts->gen.clock_divider) {
		return prof_m68k->opts->gen.clock_divider;
	}
	return 7; // Genesis 68K default; matches the KDEBUG TIMER convention in vdp.c
}

// Program counter of an m68k context. Only the NEW_CORE interpreter exposes a live ->pc field; the
// JIT struct has no equivalent, so on that (non-runtime) build we degrade to 0. HUD auto-detect and
// watchlog PC stamping are NEW_CORE features; this keeps kit_prof.o compiling in both cores.
static uint32_t kit_ctx_pc(struct m68k_context *c)
{
#ifdef NEW_CORE
	return c->pc;
#else
	(void)c;
	return 0;
#endif
}

static void kit_prof_handler(void *vcontext, uint32_t pc);

uint64_t kit_abs_cycle68k(uint32_t mclk)
{
	return (rebase_total + mclk) / clock_divider();
}

static uint8_t hit_logged(const kit_bracket *b)
{
	return prof_hits_enabled && (!prof_hits_filter || b->hit_sel);
}

// prof hits: a bracket opened at cycle `now`
static void hit_open(kit_bracket *b, uint32_t now)
{
	if (!hit_logged(b)) {
		return;
	}
	b->hit_frame = prof_vdp ? prof_vdp->frame : 0;
	b->hit_at = have_row_start ? (int32_t)((now - row_start_cycle) / clock_divider()) : -1;
}

// prof hits: a bracket closed at cycle `now`, `len` MCLK after it opened
static void hit_close(kit_bracket *b, uint32_t now, uint32_t len)
{
	if (!hit_logged(b)) {
		return;
	}
	char line[160];
	snprintf(line, sizeof(line), "KIT HIT frame=%u %s at=%d cycles=%u row=%u end=%llu", b->hit_frame, b->name,
		b->hit_at, len / clock_divider(), prof_vdp ? prof_vdp->frame : 0,
		(unsigned long long)kit_abs_cycle68k(now));
	kit_emit_line(line);
}

// Is addr still needed by some bracket's breakpoint (start, an end, a func's armed return)?
static uint8_t prof_addr_in_use(uint32_t addr, const kit_bracket *except)
{
	for (uint8_t i = 0; i < num_brackets; i++) {
		const kit_bracket *b = &brackets[i];
		if (!b->in_use) {
			continue;
		}
		if (b->start_addr == addr) {
			return 1;
		}
		for (uint8_t e = 0; e < b->num_ends; e++) {
			if (b->end_addrs[e] == addr) {
				return 1;
			}
		}
		if (b != except && b->is_func && b->active && b->ret_addr == addr) {
			return 1;
		}
	}
	return 0;
}

static void func_disarm(kit_bracket *b)
{
	b->active = 0;
	if (prof_m68k && !prof_addr_in_use(b->ret_addr, b)) {
		remove_breakpoint(prof_m68k, b->ret_addr);
	}
}

// A func bracket: entered at its start address with a7 pointing at the return address (jsr/bsr,
// or a tail jmp from a caller whose own return address is there), closed when execution reaches
// that return address with a7 back above it -- whichever rts or jmp the function leaves by.
static void func_pass(kit_bracket *b, struct m68k_context *context, uint32_t pc)
{
	uint32_t sp = context->aregs[7];
	if (pc == b->start_addr) {
		if (b->active && sp < b->entry_sp) {
			return; // nested call (recursion, or an interrupt calling it): part of the outer one
		}
		if (b->active) {
			func_disarm(b); // the previous call never returned to its caller (stack reset): restart
		}
		uint32_t mask = context->opts->gen.address_mask;
		b->entry_sp = sp;
		b->ret_addr = ((uint32_t)m68k_instruction_fetch(sp & mask, context) << 16
			| m68k_instruction_fetch((sp + 2) & mask, context)) & mask;
		b->start_cycle = context->cycles;
		b->active = 1;
		hit_open(b, context->cycles);
		insert_breakpoint(context, b->ret_addr, kit_prof_handler);
	} else if (b->active && pc == b->ret_addr && sp == b->entry_sp + 4) {
		b->accum_mclk += context->cycles - b->start_cycle;
		b->hits++;
		hit_close(b, context->cycles, context->cycles - b->start_cycle);
		func_disarm(b);
	}
}

// Single dispatching handler installed at both the start and end address of every bracket.
// Enter at <start>: snapshot cycles, mark active (re-entry restarts the bracket).
// Exit  at <end>:   if active, accumulate (cycles - start), bump hits, clear active.
// A lap has one address: each pass closes the interval opened by the previous pass and opens the
// next, so its first pass ever produces no hit and every later pass produces exactly one.
static void kit_prof_handler(void *vcontext, uint32_t pc)
{
	struct m68k_context *context = vcontext;
	if (!prof_m68k) {
		prof_m68k = context;
	}
	for (uint8_t i = 0; i < num_brackets; i++) {
		kit_bracket *b = &brackets[i];
		if (!b->in_use) {
			continue;
		}
		if (b->is_func) {
			func_pass(b, context, pc);
			continue;
		}
		if (b->is_lap) {
			if (pc == b->start_addr) {
				if (b->active) {
					b->accum_mclk += context->cycles - b->start_cycle;
					b->hits++;
					hit_close(b, context->cycles, context->cycles - b->start_cycle);
				}
				b->start_cycle = context->cycles;
				b->active = 1;
				hit_open(b, context->cycles);
			}
			continue;
		}
		if (pc == b->start_addr) {
			b->start_cycle = context->cycles;
			b->active = 1;
			hit_open(b, context->cycles);
			continue;
		}
		for (uint8_t e = 0; e < b->num_ends; e++) {
			if (pc == b->end_addrs[e]) {
				if (b->active) {
					b->accum_mclk += context->cycles - b->start_cycle;
					b->hits++;
					hit_close(b, context->cycles, context->cycles - b->start_cycle);
					b->active = 0;
				}
				break;
			}
		}
	}
}

void kit_prof_set_context(struct m68k_context *m68k)
{
	if (m68k && !prof_m68k) {
		prof_m68k = m68k;
	}
}

void kit_prof_set_vdp(struct vdp_context *vdp)
{
	if (vdp && !prof_vdp) {
		prof_vdp = vdp;
	}
}

static kit_bracket *kit_prof_alloc(const char *name)
{
	if (!prof_m68k) {
		warning("kit_prof: no m68k context (Genesis system) yet; cannot register bracket '%s'\n", name);
		return NULL;
	}
	if (num_brackets >= KIT_PROF_MAX_BRACKETS) {
		warning("kit_prof: bracket table full (max %d), ignoring '%s'\n", KIT_PROF_MAX_BRACKETS, name);
		return NULL;
	}
	for (uint8_t i = 0; i < num_brackets; i++) {
		if (brackets[i].in_use && !strcmp(brackets[i].name, name)) {
			warning("kit_prof: duplicate bracket name '%s'\n", name);
			return NULL;
		}
	}
	kit_bracket *b = &brackets[num_brackets];
	memset(b, 0, sizeof(*b));
	strncpy(b->name, name, KIT_PROF_NAME_LEN - 1);
	b->name[KIT_PROF_NAME_LEN - 1] = 0;
	b->in_use = 1;
	num_brackets++;
	return b;
}

uint8_t kit_prof_add_bracket(const char *name, uint32_t start_addr, const uint32_t *end_addrs, uint8_t num_ends)
{
	if (!num_ends || num_ends > KIT_PROF_MAX_ENDS) {
		warning("kit_prof: bracket '%s' needs 1 to %d end addresses\n", name, KIT_PROF_MAX_ENDS);
		return 1;
	}
	kit_bracket *b = kit_prof_alloc(name);
	if (!b) {
		return 1;
	}
	b->start_addr = start_addr;
	insert_breakpoint(prof_m68k, start_addr, kit_prof_handler);
	for (uint8_t e = 0; e < num_ends; e++) {
		b->end_addrs[e] = end_addrs[e];
		insert_breakpoint(prof_m68k, end_addrs[e], kit_prof_handler);
	}
	b->num_ends = num_ends;
	return 0;
}

uint8_t kit_prof_add_func(const char *name, uint32_t entry_addr)
{
	kit_bracket *b = kit_prof_alloc(name);
	if (!b) {
		return 1;
	}
	b->start_addr = entry_addr;
	b->is_func = 1;
	insert_breakpoint(prof_m68k, entry_addr, kit_prof_handler);
	return 0;
}

uint8_t kit_prof_add_lap(const char *name, uint32_t addr)
{
	kit_bracket *b = kit_prof_alloc(name);
	if (!b) {
		return 1;
	}
	b->start_addr = addr;
	b->is_lap = 1;
	insert_breakpoint(prof_m68k, addr, kit_prof_handler);
	return 0;
}

void kit_prof_clear(void)
{
	if (prof_m68k) {
		for (uint8_t i = 0; i < num_brackets; i++) {
			if (brackets[i].in_use) {
				remove_breakpoint(prof_m68k, brackets[i].start_addr);
				for (uint8_t e = 0; e < brackets[i].num_ends; e++) {
					remove_breakpoint(prof_m68k, brackets[i].end_addrs[e]);
				}
				if (brackets[i].is_func && brackets[i].active) {
					remove_breakpoint(prof_m68k, brackets[i].ret_addr);
				}
			}
		}
	}
	memset(brackets, 0, sizeof(brackets));
	num_brackets = 0;
	have_last_frame_cycle = 0;
	// "clear" is a full profiler reset: also drop the log-enable flag so `prof clear` on its own
	// stops KIT PROF emission (VHASH is controlled separately by `vramhash off`).
	prof_log_enabled = 0;
	prof_hits_enabled = 0;
	prof_hits_filter = 0;
	have_row_start = 0;
	kit_count_off();
}

void kit_prof_set_log(uint8_t on)
{
	prof_log_enabled = on ? 1 : 0;
}

void kit_prof_set_hits(uint8_t on)
{
	if (on && !prof_hits_enabled) {
		have_row_start = 0; // known from the next frame boundary on
	}
	prof_hits_enabled = on ? 1 : 0;
	prof_hits_filter = 0;
	for (uint8_t i = 0; i < num_brackets; i++) {
		brackets[i].hit_sel = 0;
	}
}

uint8_t kit_prof_hits_only(const char *name)
{
	for (uint8_t i = 0; i < num_brackets; i++) {
		if (brackets[i].in_use && !strcmp(brackets[i].name, name)) {
			brackets[i].hit_sel = 1;
			prof_hits_filter = 1;
			return 0;
		}
	}
	warning("kit_prof: prof hits: no bracket named '%s'\n", name);
	return 1;
}

void kit_prof_set_vramhash(uint8_t on)
{
	vramhash_enabled = on ? 1 : 0;
}

FILE *kit_line_file;
void (*kit_line_tap)(const char *line);

void kit_emit_line(const char *line)
{
	if (kit_line_tap) {
		kit_line_tap(line);
	}
	if (kit_line_file) {
		fprintf(kit_line_file, "%s\n", line);
		fflush(kit_line_file);
		return;
	}
	// Same branch as the KDEBUG output in vdp.c so the host log pipeline sees it,
	// and so gdb-remote (pipe) stays clean when stdout messages are disabled.
	if (is_stdout_enabled()) {
		init_terminal();
		printf("%s\n", line);
		fflush(stdout);
	} else {
		fprintf(stderr, "%s\n", line);
	}
}

static uint32_t fnv1a(uint32_t hash, const uint8_t *data, uint32_t len)
{
	for (uint32_t i = 0; i < len; i++) {
		hash ^= data[i];
		hash *= 16777619u;
	}
	return hash;
}

// FNV-1a 32-bit over: vdpmem[0..VRAM_SIZE) bytes, then each cram[0..CRAM_SIZE) word
// (low byte then high byte), then each vsram[0..MAX_VSRAM_SIZE) word (low then high).
static uint32_t compute_vramhash(struct vdp_context *vdp)
{
	uint32_t hash = 2166136261u;
	hash = fnv1a(hash, vdp->vdpmem, VRAM_SIZE);
	for (uint32_t i = 0; i < CRAM_SIZE; i++) {
		uint16_t w = vdp->cram[i];
		uint8_t bytes[2] = { (uint8_t)(w & 0xFF), (uint8_t)(w >> 8) };
		hash = fnv1a(hash, bytes, 2);
	}
	for (uint32_t i = 0; i < MAX_VSRAM_SIZE; i++) {
		uint16_t w = vdp->vsram[i];
		uint8_t bytes[2] = { (uint8_t)(w & 0xFF), (uint8_t)(w >> 8) };
		hash = fnv1a(hash, bytes, 2);
	}
	return hash;
}

static void emit_vramhash(struct vdp_context *vdp)
{
	char line[64];
	snprintf(line, sizeof(line), "KIT VHASH frame=%u hash=%08x", vdp->frame, compute_vramhash(vdp));
	kit_emit_line(line);
}

// ===========================================================================
// FEATURE A: HUD -- Game FPS + CPU%.
// ===========================================================================

static void kit_hud_recompute_thresholds(void)
{
	uint32_t div = clock_divider();
	idle_gap_max_mclk = (uint32_t)HUD_IDLE_GAP_68K * div;
}

// GAP method: fires once per idle-loop iteration. A short delta since the previous hit means the
// CPU just went round the wait loop (idle time); a large delta means it left the loop to do real
// work or serviced an interrupt (excluded from idle -- this is why one address suffices and
// interrupt-handler time never counts as idle). Spinning also stamps idle_spun_this_frame, which
// kit_hud_frame folds into the threshold-free spin-frame FPS fallback (see heuristic_frame_count).
// last_idle_hit is an absolute MCLK snapshot, rebased in kit_prof_rebase().
static void kit_hud_idle_handler(void *vcontext, uint32_t pc)
{
	struct m68k_context *context = vcontext;
	(void)pc;
	if (!prof_m68k) {
		prof_m68k = context;
	}
	uint32_t now = context->cycles;
	if (have_last_idle_hit) {
		uint32_t delta = now - last_idle_hit; // MCLK, wraparound-safe
		if (delta <= idle_gap_max_mclk) {
			idle_accum += delta;
			idle_spun_this_frame = 1; // the loop actually spun this frame (see heuristic_frame_count)
		}
	} else {
		have_last_idle_hit = 1;
	}
	last_idle_hit = now;
}

static void kit_hud_marker_handler(void *vcontext, uint32_t pc)
{
	(void)vcontext;
	(void)pc;
	marker_hits++;
}

static void kit_hud_remove_idle_bp(void)
{
	if (hud_idle_armed && prof_m68k) {
		remove_breakpoint(prof_m68k, hud_idle_addr);
	}
	hud_idle_armed = 0;
	hud_idle_addr = 0;
	have_last_idle_hit = 0;
}

static void kit_hud_install_idle_bp(uint32_t addr)
{
	kit_hud_remove_idle_bp();
	if (addr && prof_m68k) {
		insert_breakpoint(prof_m68k, addr, kit_hud_idle_handler);
		hud_idle_addr = addr;
		hud_idle_armed = 1;
	}
}

static void kit_hud_install_marker_bp(uint32_t addr)
{
	if (hud_marker_armed && prof_m68k) {
		remove_breakpoint(prof_m68k, hud_marker_addr);
	}
	hud_marker_armed = 0;
	hud_marker_addr = 0;
	if (addr && prof_m68k) {
		insert_breakpoint(prof_m68k, addr, kit_hud_marker_handler);
		hud_marker_addr = addr;
		hud_marker_armed = 1;
	}
}

// One PC sample per frame into the calibration histogram. At the end of each 120-frame window, if a
// single address holds >= 50% of samples it becomes the armed idle address (re-arming if it moved);
// otherwise the idle breakpoint is disarmed (the game isn't idling). Sampling continues across
// windows so a scene change with a different wait loop re-calibrates within ~2s.
static void kit_hud_sample_pc(void)
{
	if (!prof_m68k) {
		return;
	}
	uint32_t pc = kit_ctx_pc(prof_m68k);
	int slot = -1;
	for (uint8_t i = 0; i < hist_used; i++) {
		if (hist_addr[i] == pc) {
			slot = i;
			break;
		}
	}
	if (slot < 0 && hist_used < HUD_HIST_SIZE) {
		slot = hist_used++;
		hist_addr[slot] = pc;
		hist_cnt[slot] = 0;
	}
	if (slot >= 0) {
		hist_cnt[slot]++;
	}
	hist_total++;

	if (++hud_calib_frames >= HUD_CALIB_FRAMES) {
		// A busy-wait loop spans several instructions, so vblank-moment samples spread across
		// 2-5 nearby addresses and no SINGLE one need reach 50% even on a fully idle game.
		// Judge by CLUSTER: for each sampled address, sum the counts of all samples within
		// +/-HUD_CLUSTER_RADIUS bytes; the dominant cluster decides, and we arm the cluster's
		// modal address (any in-loop instruction hits every iteration, so the mode suffices).
		uint32_t best = 0, best_cluster = 0, best_self = 0;
		for (uint8_t i = 0; i < hist_used; i++) {
			uint32_t cluster = 0;
			for (uint8_t j = 0; j < hist_used; j++) {
				uint32_t d = hist_addr[i] > hist_addr[j] ? hist_addr[i] - hist_addr[j]
																								 : hist_addr[j] - hist_addr[i];
				if (d <= HUD_CLUSTER_RADIUS) {
					cluster += hist_cnt[j];
				}
			}
			if (cluster > best_cluster || (cluster == best_cluster && hist_cnt[i] > best_self)) {
				best_cluster = cluster;
				best_self = hist_cnt[i];
				best = hist_addr[i];
			}
		}
		if (hist_total && best_cluster * 2 >= hist_total) {
			if (!hud_idle_armed || hud_idle_addr != best) {
				kit_hud_install_idle_bp(best);
			}
		} else {
			if (hud_idle_armed) {
				kit_hud_remove_idle_bp();
			}
		}
		hud_auto_calibrated = 1;
		hist_used = 0;
		hist_total = 0;
		hud_calib_frames = 0;
	}
}

// Window rollup: fold the 60-frame accumulators into game_fps + cpu_pct, refresh the title suffix,
// emit a KIT HUD line, and zero the window.
static void kit_hud_rollup(uint32_t frame)
{
	uint32_t total_window = 0;
	if (prof_m68k && have_window_start) {
		total_window = prof_m68k->cycles - hud_window_start_cycle; // MCLK, wraparound-safe
	}
	uint32_t frames = hud_window_frames ? hud_window_frames : 1;
	// Game FPS source: marker (exact) > gap heuristic (needs an ARMED idle bp — the
	// heuristic counter only ticks in the idle handler) > unknown. Without either,
	// 0.0 would be a lie; show "--" instead.
	uint8_t heuristic = 0, have_fps = 1;
	uint32_t count = 0;
	const char *src;
	if (hud_marker_armed) {
		count = marker_hits;
		src = "marker";
	} else if (hud_idle_armed) {
		count = heuristic_frame_count;
		heuristic = 1;
		src = "gap";
	} else if (have_vchange_prev) {
		count = vchange_count; // tier-3: VRAM-change rate (never-waiting game)
		heuristic = 1;
		src = "vchange";
	} else {
		have_fps = 0;
		src = "none";
	}
	float game_fps = have_fps ? (float)count * (float)HUD_WINDOW_FRAMES / (float)frames : -1.0f;

	int cpu_pct;
	if (hud_idle_armed && total_window) {
		uint64_t idle_pct = (uint64_t)idle_accum * 100u / total_window;
		int c = 100 - (int)idle_pct;
		if (c < 0) {
			c = 0;
		}
		if (c > 100) {
			c = 100;
		}
		cpu_pct = c;
	} else if (hud_idle_auto && !hud_auto_calibrated) {
		cpu_pct = -1; // still calibrating -> display "--"
	} else {
		cpu_pct = 100; // no idle loop armed -> treat as fully busy
	}

	char idlebuf[16];
	const char *idle_field;
	if (hud_idle_armed) {
		snprintf(idlebuf, sizeof(idlebuf), "%06x", hud_idle_addr & 0xFFFFFF);
		idle_field = idlebuf;
	} else if (hud_idle_auto && !hud_auto_calibrated) {
		idle_field = "auto-pending";
	} else {
		idle_field = "none";
	}

	char fpsbuf[24];
	if (have_fps) {
		snprintf(fpsbuf, sizeof(fpsbuf), "%sGame %.1f fps", heuristic ? "~" : "", game_fps);
	} else {
		snprintf(fpsbuf, sizeof(fpsbuf), "Game -- fps");
	}
	if (cpu_pct < 0) {
		snprintf(hud_text, sizeof(hud_text), "%s / CPU --%%", fpsbuf);
	} else {
		snprintf(hud_text, sizeof(hud_text), "%s / CPU %d%%", fpsbuf, cpu_pct);
	}

	char line[160];
	snprintf(line, sizeof(line), "KIT HUD frame=%u game_fps=%.1f cpu=%d src=%s idle=%s",
		frame, game_fps, cpu_pct, src, idle_field);
	kit_emit_line(line);

	idle_accum = 0;
	heuristic_frame_count = 0;
	marker_hits = 0;
	vchange_count = 0;
	hud_window_frames = 0;
	if (prof_m68k) {
		hud_window_start_cycle = prof_m68k->cycles;
		have_window_start = 1;
	}
}

static void kit_hud_frame(struct vdp_context *vdp)
{
	uint32_t frame = vdp->frame;
	// PC sampling is in kit_prof_scanline() (rotating target line): sampling at the frame-push
	// moment would be biased into the vint handler.
	if (idle_spun_this_frame) {
		heuristic_frame_count++; // spin-frame FPS fallback: this vblank period saw real waiting
		idle_spun_this_frame = 0;
	}
	// Tier-3 fallback (see vchange_count): only when neither better source exists.
	if (!hud_marker_armed && !hud_idle_armed) {
		uint32_t h = compute_vramhash(vdp);
		if (have_vchange_prev && h != vchange_prev_hash) {
			vchange_count++;
		}
		vchange_prev_hash = h;
		have_vchange_prev = 1;
	}
	hud_window_frames++;
	if (hud_window_frames >= HUD_WINDOW_FRAMES) {
		kit_hud_rollup(frame);
	}
}

// Called once per output scanline from vdp.c's advance_output_line(). Samples the 68K PC on one
// rotating target line per frame (89 is coprime with 224 -> every line gets sampled over 224
// frames), giving a time-weighted picture of where the CPU spends its frame.
void kit_prof_scanline(struct vdp_context *vdp)
{
	if (!hud_enabled || !hud_idle_auto || !prof_m68k) {
		return;
	}
	if (vdp->vcounter != hud_target_line || line_sampled_frame == vdp->frame) {
		return;
	}
	line_sampled_frame = vdp->frame;
	hud_target_line = (uint16_t)((hud_target_line + 89u) % 224u);
	kit_hud_sample_pc();
}

void kit_hud_on(void)
{
	hud_enabled = 1;
	kit_hud_recompute_thresholds();
	idle_accum = 0;
	heuristic_frame_count = 0;
	marker_hits = 0;
	vchange_count = 0;
	hud_window_frames = 0;
	have_last_idle_hit = 0;
	if (prof_m68k) {
		hud_window_start_cycle = prof_m68k->cycles;
		have_window_start = 1;
	} else {
		have_window_start = 0;
	}
	// Default idle accounting is auto-discovery unless the user pinned a manual address.
	if (hud_idle_auto) {
		hist_used = 0;
		hist_total = 0;
		hud_calib_frames = 0;
		hud_auto_calibrated = 0;
	}
}

void kit_hud_off(void)
{
	hud_enabled = 0;
	hud_text[0] = 0;
	kit_hud_remove_idle_bp();
	kit_hud_install_marker_bp(0);
}

void kit_hud_set_gamefps(uint32_t addr)
{
	kit_hud_install_marker_bp(addr);
	marker_hits = 0;
}

void kit_hud_set_idle_manual(uint32_t addr)
{
	hud_idle_auto = 0;
	kit_hud_install_idle_bp(addr);
	idle_accum = 0;
}

void kit_hud_set_idle_auto(void)
{
	hud_idle_auto = 1;
	kit_hud_remove_idle_bp();
	hist_used = 0;
	hist_total = 0;
	hud_calib_frames = 0;
	hud_auto_calibrated = 0;
	idle_accum = 0;
}

void kit_hud_set_fpsgap(uint32_t cycles68k)
{
	// Obsolete, kept so `hud fpsgap N` stays harmless.
	(void)cycles68k;
	warning("hud fpsgap is obsolete (spin-frame heuristic needs no threshold); ignored\n");
}

const char *kit_prof_hud_text(void)
{
	return hud_enabled ? hud_text : "";
}

// ===========================================================================
// FEATURE B: watchlog -- cycle-stamped RAM write logging (NEW_CORE write path).
// ===========================================================================

void kit_watch_add(uint32_t addr)
{
	addr &= 0xFFFFFF; // as the bus sees it: SGDK links work RAM at E0FF0000
	if (kit_watch_count >= KIT_WATCH_MAX) {
		warning("kit_watch: table full (max %d), ignoring %06x\n", KIT_WATCH_MAX, addr);
		return;
	}
	for (uint32_t i = 0; i < kit_watch_count; i++) {
		if (kit_watch_addr[i] == addr) {
			return; // already watched
		}
	}
	kit_watch_addr[kit_watch_count++] = addr;
}

// "watchlog stack <n>": each KIT WATCH line is followed by "KIT WATCHSTACK sp=<a7> +<off>:<long> ..." with the
// longwords from a7 up to the top of work RAM that look like return addresses (even, 0x200..0x3FFFFF), at most
// <n> (0 = off, 256 max), so the call chain of the write can be read back. Data that looks like code addresses
// gives extra entries. <off> is hex. Interpreter core only, as watchlog.
static uint32_t kit_watch_stack_longs;

void kit_watch_set_stack(uint32_t longs)
{
	kit_watch_stack_longs = longs > 256 ? 256 : longs;
}

static void kit_watch_emit_stack(struct m68k_context *context)
{
	if (!kit_watch_stack_longs || !current_system || current_system->type != SYSTEM_GENESIS) {
		return;
	}
	genesis_context *gen = (genesis_context *)current_system;
	uint32_t sp = context->aregs[7] & 0xFFFFFF;
	static char line[256 * 18 + 64];
	int n = snprintf(line, sizeof(line), "KIT WATCHSTACK sp=%06x", sp);
	uint32_t found = 0;
	for (uint32_t a = sp & ~1u; a >= 0xFF0000 && a + 4 <= 0x1000000 && found < kit_watch_stack_longs; a += 2) {
		uint32_t v = ((uint32_t)gen->work_ram[(a & 0xFFFF) >> 1] << 16) | gen->work_ram[((a + 2) & 0xFFFF) >> 1];
		if (v >= 0x200 && v < 0x400000 && !(v & 1)) {
			n += snprintf(line + n, sizeof(line) - n, " +%x:%06x", a - sp, v);
			found++;
		}
	}
	kit_emit_line(line);
}

void kit_watch_clear(void)
{
	kit_watch_count = 0;
	kit_watch_emitted = 0;
	kit_watch_suppressed = 0;
	kit_watch_stack_longs = 0;
}

// Called from the interpreter write helpers (m68k_util.c) only when kit_watch_count != 0. A watched
// byte W matches a write to [addr, addr+size). PC is context->pc at write time: in the NEW_CORE
// interpreter that is the prefetch pointer (a couple of bytes past the writing instruction's start),
// so treat it as approximate. cycle is reported in 68K cycles (MCLK / divider).
void kit_watch_check(struct m68k_context *context, uint32_t addr, uint32_t val, uint8_t size)
{
	for (uint32_t i = 0; i < kit_watch_count; i++) {
		uint32_t w = kit_watch_addr[i];
		if (w < addr || w >= addr + size) {
			continue;
		}
		if (kit_watch_emitted >= KIT_WATCH_FRAME_CAP) {
			kit_watch_suppressed++;
			continue;
		}
		uint32_t div = (context->opts && context->opts->gen.clock_divider)
			? context->opts->gen.clock_divider : 7;
		uint32_t maskval = (size == 2) ? (val & 0xFFFF) : (val & 0xFF);
		char line[96];
		snprintf(line, sizeof(line),
			"KIT WATCH frame=%u cycle=%u pc=%06x addr=%06x val=%04x w%u",
			kit_cur_frame, context->cycles / div, kit_ctx_pc(context) & 0xFFFFFF,
			addr & 0xFFFFFF, maskval, (unsigned)(size * 8));
		kit_emit_line(line);
		kit_watch_emit_stack(context);
		kit_watch_emitted++;
	}
}

// ===========================================================================
// FEATURE C: vramdump -- one-shot binary VRAM/CRAM/VSRAM/regs snapshot.
// ===========================================================================
//
// Binary file format ("KITVDMP1"), all multi-byte fields little-endian:
//
//   offset  size            field
//   0       8                magic "KITVDMP1" (no trailing NUL)
//   8       4 (u32)           vram_size    -- VRAM_SIZE (vdp.h); bytes of VRAM that follow
//   12      4 (u32)           cram_count   -- CRAM_SIZE (vdp.h); u16 CRAM entries that follow
//   16      4 (u32)           vsram_count  -- MAX_VSRAM_SIZE (vdp.h); u16 VSRAM entries that follow
//   20      4 (u32)           reg_count    -- VDP_REGS (vdp.h); u8 register bytes that follow
//   24      vram_size         VRAM bytes, verbatim (vdp->vdpmem[0 .. vram_size))
//   ...     cram_count*2      CRAM entries, u16 LE each, RAW as stored (vdp->cram[]; see below)
//   ...     vsram_count*2     VSRAM entries, u16 LE each, RAW as stored (vdp->vsram[])
//   ...     reg_count         VDP registers, u8 each (vdp->regs[])
//
// CRAM raw -> 9-bit 0x0BGR: write_cram_internal() (vdp.c) stores the 16-bit word exactly as
// written to the CRAM port, unmasked (in Mode 5; Mode 4 writes are pre-expanded to the same
// layout). The hardware layout is 0000 BBB0 GGG0 RRR0 -- bits 1-3 RED, bits 5-7 GREEN, bits 9-11
// BLUE -- so the classic 9-bit "0x0BGR" colour word (the value SGDK palettes use, e.g. 0x0E00 =
// full blue, 0x000E = full red, 0x0EEE = white) is recovered by simply masking the don't-care bits:
//   uint16_t bgr9 = raw & CRAM_BITS;   // CRAM_BITS == 0x0EEE (vdp.h)
// or, as separate 3-bit components (each nibble holds its component in bits 3-1, so nibble
// values are the even 0x0,0x2,..,0xE):
//   uint8_t red   = (bgr9 >> 1) & 0x7;
//   uint8_t green = (bgr9 >> 5) & 0x7;
//   uint8_t blue  = (bgr9 >> 9) & 0x7;
//
// This mirrors compute_vramhash() exactly, buffer-for-buffer and byte-for-byte (VRAM, then each
// CRAM word low-byte-then-high-byte, then each VSRAM word low-byte-then-high-byte): an FNV-1a hash
// recomputed over this dump's VRAM+CRAM+VSRAM bytes, in file order, must equal the KIT VHASH value
// logged for the same frame number. Note vsram_count is always MAX_VSRAM_SIZE (64), the full
// backing array compute_vramhash() hashes -- not vdp->vsram_size (the hardware-visible count, 40
// or 64 depending on region/model) -- so the dump stays bit-faithful to the hash even though a few
// trailing VSRAM entries may be unused by hardware in 40-word mode. Regs are NOT part of the hash
// (compute_vramhash never reads them); they are included here for plane/scroll/table decoding.
#define KIT_VDUMP_MAGIC "KITVDMP1"
#define KIT_VDUMP_MAGIC_LEN 8

#define KIT_VDUMP_QUEUE 8
static char   *vramdump_pending[KIT_VDUMP_QUEUE];  // taken in order at the next frame boundary
static uint8_t vramdump_count;

void kit_prof_request_vramdump(const char *path)
{
	if (!path || !*path) {
		return;
	}
	if (vramdump_count == KIT_VDUMP_QUEUE) {
		warning("kit_prof: more than %d vramdumps pending in one frame, ignoring '%s'\n", KIT_VDUMP_QUEUE, path);
		return;
	}
	vramdump_pending[vramdump_count++] = strdup(path);
}

static uint8_t kit_vdump_write_u32le(FILE *f, uint32_t v)
{
	uint8_t b[4] = { (uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24) };
	return fwrite(b, 1, sizeof(b), f) == sizeof(b);
}

static uint8_t kit_vdump_write_u16le(FILE *f, uint16_t v)
{
	uint8_t b[2] = { (uint8_t)v, (uint8_t)(v >> 8) };
	return fwrite(b, 1, sizeof(b), f) == sizeof(b);
}

// Write the KITVDMP1 snapshot for `vdp` to `path`, via a `<path>.tmp` + rename so a concurrently
// polling watcher never observes a partial file. Called only from kit_prof_frame(), i.e. at a
// frame boundary, so the snapshot is tear-free and coherent with the KIT VHASH for the same frame.
static void kit_prof_do_vramdump(struct vdp_context *vdp, const char *path)
{
	char tmp_path[1200];
	int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	if (n <= 0 || n >= (int)sizeof(tmp_path)) {
		warning("kit_prof: vramdump path too long, ignoring '%s'\n", path);
		return;
	}
	FILE *f = fopen(tmp_path, "wb");
	if (!f) {
		warning("kit_prof: vramdump failed to open '%s' for writing\n", tmp_path);
		return;
	}

	const uint32_t vram_size = VRAM_SIZE;
	const uint32_t cram_count = CRAM_SIZE;
	const uint32_t vsram_count = MAX_VSRAM_SIZE;
	const uint32_t reg_count = VDP_REGS;

	uint8_t ok = 1;
	ok = ok && fwrite(KIT_VDUMP_MAGIC, 1, KIT_VDUMP_MAGIC_LEN, f) == KIT_VDUMP_MAGIC_LEN;
	ok = ok && kit_vdump_write_u32le(f, vram_size);
	ok = ok && kit_vdump_write_u32le(f, cram_count);
	ok = ok && kit_vdump_write_u32le(f, vsram_count);
	ok = ok && kit_vdump_write_u32le(f, reg_count);
	ok = ok && fwrite(vdp->vdpmem, 1, vram_size, f) == vram_size;
	for (uint32_t i = 0; i < cram_count && ok; i++) {
		ok = kit_vdump_write_u16le(f, vdp->cram[i]);
	}
	for (uint32_t i = 0; i < vsram_count && ok; i++) {
		ok = kit_vdump_write_u16le(f, vdp->vsram[i]);
	}
	ok = ok && fwrite(vdp->regs, 1, reg_count, f) == reg_count;

	if (fclose(f) != 0) {
		ok = 0;
	}
	if (!ok) {
		warning("kit_prof: vramdump write error for '%s'\n", tmp_path);
		remove(tmp_path);
		return;
	}
#ifdef _WIN32
	remove(path); // Windows rename() does not overwrite an existing destination file
#endif
	if (rename(tmp_path, path) != 0) {
		warning("kit_prof: vramdump rename '%s' -> '%s' failed\n", tmp_path, path);
		remove(tmp_path);
		return;
	}
	char line[1200];
	snprintf(line, sizeof(line), "KIT VDUMP frame=%u file=%s", vdp->frame, path);
	kit_emit_line(line);
}

// ===========================================================================
// FEATURE C2: ramdump -- one-shot binary 68K work RAM + register snapshot.
// ===========================================================================
//
// Binary file format ("KITRDMP1"), taken at the same frame boundary as vramdump; multi-byte header
// fields little-endian:
//
//   offset  size            field
//   0       8                magic "KITRDMP1" (no trailing NUL)
//   8       4 (u32)           frame        -- the frame that just ended (as in KIT RDUMP frame=)
//   12      4 (u32)           reg_count    -- u32 registers that follow (19)
//   16      4 (u32)           ram_size     -- bytes of work RAM that follow (65536)
//   20      reg_count*4       d0-d7, a0-a7 (a7 = the active stack pointer), pc (address of the next
//                             instruction), sr (16 bits, CCR included), other_sp (the inactive stack
//                             pointer: USP in supervisor mode, SSP in user mode); u32 LE each
//   ...     ram_size          work RAM 0xFF0000-0xFFFFFF in 68000 byte order (big-endian words)
//
// A reader must use reg_count and ram_size from the header: later versions may append registers.
#define KIT_RDUMP_MAGIC "KITRDMP1"
#define KIT_RDUMP_REGS 19
#define KIT_RDUMP_QUEUE 8
static char   *ramdump_pending[KIT_RDUMP_QUEUE];  // taken in order at the next frame boundary
static uint8_t ramdump_count;

void kit_prof_request_ramdump(const char *path)
{
	if (!path || !*path) {
		return;
	}
	if (ramdump_count == KIT_RDUMP_QUEUE) {
		warning("kit_prof: more than %d ramdumps pending in one frame, ignoring '%s'\n", KIT_RDUMP_QUEUE, path);
		return;
	}
	ramdump_pending[ramdump_count++] = strdup(path);
}

static void kit_prof_do_ramdump(struct vdp_context *vdp, const char *path)
{
#ifdef NEW_CORE
	if (!current_system || current_system->type != SYSTEM_GENESIS) {
		warning("kit_prof: ramdump needs a Genesis system, ignoring '%s'\n", path);
		return;
	}
	genesis_context *gen = (genesis_context *)current_system;
	m68k_context *m = gen->m68k;
	char tmp_path[1200];
	int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	if (n <= 0 || n >= (int)sizeof(tmp_path)) {
		warning("kit_prof: ramdump path too long, ignoring '%s'\n", path);
		return;
	}
	FILE *f = fopen(tmp_path, "wb");
	if (!f) {
		warning("kit_prof: ramdump failed to open '%s' for writing\n", tmp_path);
		return;
	}
	uint32_t sr = (uint32_t)m->status << 8 | (m->xflag ? 0x10 : 0) | (m->nflag ? 0x08 : 0) | (m->zflag ? 0x04 : 0)
		| (m->vflag ? 0x02 : 0) | (m->cflag ? 0x01 : 0);
	uint32_t regs[KIT_RDUMP_REGS];
	for (int i = 0; i < 8; i++) {
		regs[i] = m->dregs[i];
		regs[8 + i] = m->aregs[i];
	}
	regs[16] = (m->pc - 2) & 0xFFFFFF; // the interpreter's pc is past the prefetched opcode
	regs[17] = sr;
	regs[18] = m->other_sp;
	uint8_t ok = fwrite(KIT_RDUMP_MAGIC, 1, 8, f) == 8;
	ok = ok && kit_vdump_write_u32le(f, vdp->frame);
	ok = ok && kit_vdump_write_u32le(f, KIT_RDUMP_REGS);
	ok = ok && kit_vdump_write_u32le(f, 0x10000);
	for (int i = 0; i < KIT_RDUMP_REGS && ok; i++) {
		ok = kit_vdump_write_u32le(f, regs[i]);
	}
	for (uint32_t i = 0; i < 0x8000 && ok; i++) {
		uint8_t b[2] = { (uint8_t)(gen->work_ram[i] >> 8), (uint8_t)gen->work_ram[i] };
		ok = fwrite(b, 1, 2, f) == 2;
	}
	if (fclose(f) != 0) {
		ok = 0;
	}
	if (!ok) {
		warning("kit_prof: ramdump write error for '%s'\n", tmp_path);
		remove(tmp_path);
		return;
	}
#ifdef _WIN32
	remove(path); // Windows rename() does not overwrite an existing destination file
#endif
	if (rename(tmp_path, path) != 0) {
		warning("kit_prof: ramdump rename '%s' -> '%s' failed\n", tmp_path, path);
		remove(tmp_path);
		return;
	}
	char line[1200];
	snprintf(line, sizeof(line), "KIT RDUMP frame=%u file=%s", vdp->frame, path);
	kit_emit_line(line);
#else
	(void)vdp;
	warning("kit_prof: ramdump is unsupported on the JIT core build, ignoring '%s'\n", path);
#endif
}

void kit_prof_frame(struct vdp_context *vdp)
{
	if (vdp->frame == kit_last_frame) {
		return; // already handled this frame from the other call site
	}
	kit_last_frame = vdp->frame;
	kit_cur_frame = vdp->frame;
	if (prof_hits_enabled && prof_m68k) {
		row_start_cycle = prof_m68k->cycles; // the next row, vdp->frame + 1, starts here
		have_row_start = 1;
	}

	// watchlog per-frame rollup: flush the suppression tally, then reset the per-frame caps.
	if (kit_watch_suppressed) {
		char line[64];
		snprintf(line, sizeof(line), "KIT WATCH suppressed=%u frame=%u", kit_watch_suppressed, vdp->frame);
		kit_emit_line(line);
	}
	kit_watch_emitted = 0;
	kit_watch_suppressed = 0;

	if (hud_enabled) {
		kit_hud_frame(vdp);
	}

	if (vramhash_enabled) {
		emit_vramhash(vdp);
	}

	// Zero cost when unused: a single non-null check. Take the dump here (same vdp context
	// compute_vramhash()/emit_vramhash() just used above) so it lands at this frame boundary,
	// coherent with whatever KIT VHASH was (or would be) logged for this same frame number.
	for (uint8_t i = 0; i < vramdump_count; i++) {
		kit_prof_do_vramdump(vdp, vramdump_pending[i]);
		free(vramdump_pending[i]);
		vramdump_pending[i] = NULL;
	}
	vramdump_count = 0;
	for (uint8_t i = 0; i < ramdump_count; i++) {
		kit_prof_do_ramdump(vdp, ramdump_pending[i]);
		free(ramdump_pending[i]);
		ramdump_pending[i] = NULL;
	}
	ramdump_count = 0;

	// Profiler bookkeeping runs whenever brackets exist (so the anchor stays fresh and the
	// per-frame accumulators never grow across frames), or when logging a total-only line.
	if (prof_log_enabled || num_brackets) {
		uint32_t div = clock_divider();
		uint32_t total68k = 0;
		if (prof_m68k) {
			uint32_t cur = prof_m68k->cycles;
			if (have_last_frame_cycle) {
				total68k = (cur - last_frame_cycle) / div;
			}
			last_frame_cycle = cur;
			have_last_frame_cycle = 1;
		}

		if (prof_log_enabled) {
			char line[1024];
			int off = snprintf(line, sizeof(line), "KIT PROF frame=%u total=%u", vdp->frame, total68k);
			for (uint8_t i = 0; i < num_brackets && off > 0 && off < (int)sizeof(line); i++) {
				kit_bracket *b = &brackets[i];
				if (!b->in_use) {
					continue;
				}
				off += snprintf(line + off, sizeof(line) - off, " %s=%u:%u",
					b->name, b->accum_mclk / div, b->hits);
			}
			kit_emit_line(line);
		}

		// Roll over the per-frame accumulators (active brackets keep their live start_cycle
		// so a bracket that straddles the frame boundary is attributed to its exit frame).
		for (uint8_t i = 0; i < num_brackets; i++) {
			brackets[i].accum_mclk = 0;
			brackets[i].hits = 0;
		}
	}
}

void kit_prof_rebase(uint32_t deduction)
{
	rebase_total += deduction;
	// The shared MCLK counter just had "deduction" subtracted. Re-base our saved absolute
	// snapshots by the same amount so per-frame totals and in-flight brackets stay correct.
	if (have_last_frame_cycle) {
		last_frame_cycle -= deduction;
	}
	if (have_row_start) {
		row_start_cycle -= deduction;
	}
	for (uint8_t i = 0; i < num_brackets; i++) {
		if (brackets[i].in_use && brackets[i].active) {
			brackets[i].start_cycle -= deduction;
		}
	}
	// HUD absolute snapshots.
	if (have_last_idle_hit) {
		last_idle_hit -= deduction;
	}
	if (have_window_start) {
		hud_window_start_cycle -= deduction;
	}
}

// ===========================================================================
// FEATURE D: prof count -- per-instruction execution counts (NEW_CORE interpreter).
// ===========================================================================
//
// The interpreter's breakpoint loop (cpu_dsl.py) calls kit_count_pc() (kit_prof.h) with the PC of
// every instruction it is about to execute while kit_count_len is nonzero; this file only owns the
// table. One uint64_t per 16-bit word: instructions start on even addresses, so the word index is
// (pc - start) >> 1, and a 64-bit count cannot wrap in any run.

uint32_t  kit_count_start;
uint32_t  kit_count_len;     // bytes; 0 = off (the interpreter then skips the hook entirely)
uint64_t *kit_count_tab;

static char   *kit_count_exit_path;
static uint8_t kit_count_atexit_set;

#define KIT_COUNT_MAX_LEN 0x1000000u   // the whole 24-bit address space

static void kit_count_at_exit(void)
{
	if (kit_count_len && kit_count_exit_path) {
		kit_count_dump(kit_count_exit_path);
	}
}

void kit_count_off(void)
{
	kit_count_len = 0;
	free(kit_count_tab);
	kit_count_tab = NULL;
	free(kit_count_exit_path);
	kit_count_exit_path = NULL;
}

uint8_t kit_count_arm(uint32_t start, uint32_t end, const char *path)
{
#ifndef NEW_CORE
	(void)start; (void)end; (void)path;
	warning("kit_prof: prof count needs the interpreter core (this build uses the x86 JIT)\n");
	return 1;
#else
	start &= ~1u;
	if (end <= start || end - start > KIT_COUNT_MAX_LEN) {
		warning("kit_prof: prof count range %X-%X is empty or larger than 16 MB\n", start, end);
		return 1;
	}
	kit_count_off();
	uint32_t len = (end - start + 1) & ~1u;
	kit_count_tab = calloc(len >> 1, sizeof(uint64_t));
	if (!kit_count_tab) {
		warning("kit_prof: prof count: out of memory for %X-%X\n", start, end);
		return 1;
	}
	if (path && *path) {
		kit_count_exit_path = strdup(path);
		if (!kit_count_atexit_set) {
			atexit(kit_count_at_exit);
			kit_count_atexit_set = 1;
		}
	}
	kit_count_start = start;
	kit_count_len = len; // last: the interpreter only reads the table once this is nonzero
	return 0;
#endif
}

// Written to <path>.tmp and renamed, like vramdump, so a watcher never reads a partial file.
uint8_t kit_count_dump(const char *path)
{
	if (!kit_count_len) {
		warning("kit_prof: prof countdump: counting is not armed (prof count <start> <end>)\n");
		return 1;
	}
	char tmp_path[1200];
	int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
	if (n <= 0 || n >= (int)sizeof(tmp_path)) {
		warning("kit_prof: countdump path too long, ignoring '%s'\n", path);
		return 1;
	}
	FILE *f = fopen(tmp_path, "w");
	if (!f) {
		warning("kit_prof: countdump failed to open '%s' for writing\n", tmp_path);
		return 1;
	}
	uint32_t lines = 0;
	uint64_t total = 0;
	int ok = fprintf(f, "# KIT COUNT start=%x end=%x frame=%u\n",
		kit_count_start, kit_count_start + kit_count_len, kit_cur_frame) > 0;
	for (uint32_t i = 0; ok && i < kit_count_len >> 1; i++) {
		uint64_t c = kit_count_tab[i];
		if (c) {
			ok = fprintf(f, "%x\t%llu\n", kit_count_start + (i << 1), (unsigned long long)c) > 0;
			lines++;
			total += c;
		}
	}
	if (fclose(f) != 0) {
		ok = 0;
	}
	if (!ok) {
		warning("kit_prof: countdump write error for '%s'\n", tmp_path);
		remove(tmp_path);
		return 1;
	}
#ifdef _WIN32
	remove(path);
#endif
	if (rename(tmp_path, path) != 0) {
		warning("kit_prof: countdump rename '%s' -> '%s' failed\n", tmp_path, path);
		remove(tmp_path);
		return 1;
	}
	char line[1300];
	snprintf(line, sizeof(line), "KIT COUNT frame=%u file=%s addrs=%u total=%llu",
		kit_cur_frame, path, lines, (unsigned long long)total);
	kit_emit_line(line);
	return 0;
}

// ===========================================================================
// Symbols for prof addresses (--sym FILE / `sym FILE`): an ELF's .symtab, or `nm` output.
// ===========================================================================

typedef struct {
	char    *name;
	uint32_t addr;
} kit_sym;

static kit_sym *syms;
static uint32_t num_syms, syms_cap;

static void sym_add(const char *name, size_t len, uint32_t addr)
{
	if (!len) {
		return;
	}
	if (num_syms == syms_cap) {
		syms_cap = syms_cap ? syms_cap * 2 : 1024;
		syms = realloc(syms, syms_cap * sizeof(kit_sym));
	}
	syms[num_syms].name = malloc(len + 1);
	memcpy(syms[num_syms].name, name, len);
	syms[num_syms].name[len] = 0;
	syms[num_syms++].addr = addr;
}

static uint32_t elf_get(const uint8_t *p, uint8_t size, uint8_t big)
{
	uint32_t v = 0;
	for (uint8_t i = 0; i < size; i++) {
		v |= (uint32_t)p[big ? i : size - 1 - i] << (8 * (big ? size - 1 - i : i));
	}
	return v;
}

// 32-bit ELF: every FUNC, OBJECT or NOTYPE symbol of each SHT_SYMTAB section
static uint8_t sym_load_elf(const uint8_t *d, size_t n)
{
	if (n < 52 || d[4] != 1) {
		return 1;
	}
	uint8_t big = d[5] == 2;
	uint32_t shoff = elf_get(d + 32, 4, big), shentsize = elf_get(d + 46, 2, big), shnum = elf_get(d + 48, 2, big);
	if (shentsize < 40 || shoff > n || (uint64_t)shnum * shentsize > n - shoff) {
		return 1;
	}
	for (uint32_t i = 0; i < shnum; i++) {
		const uint8_t *sh = d + shoff + i * shentsize;
		if (elf_get(sh + 4, 4, big) != 2) { // SHT_SYMTAB
			continue;
		}
		uint32_t off = elf_get(sh + 16, 4, big), size = elf_get(sh + 20, 4, big), link = elf_get(sh + 24, 4, big);
		if (link >= shnum || off > n || size > n - off) {
			return 1;
		}
		const uint8_t *str_sh = d + shoff + link * shentsize;
		uint32_t str_off = elf_get(str_sh + 16, 4, big), str_size = elf_get(str_sh + 20, 4, big);
		if (str_off > n || str_size > n - str_off) {
			return 1;
		}
		for (uint32_t s = 16; s + 16 <= size; s += 16) { // entry 0 is the null symbol
			const uint8_t *e = d + off + s;
			uint32_t name = elf_get(e, 4, big);
			uint8_t type = e[12] & 0xF;
			if (type > 2 || !name || name >= str_size || !elf_get(e + 14, 2, big)) { // undefined: shndx 0
				continue;
			}
			const char *nm = (const char *)d + str_off + name;
			const char *nul = memchr(nm, 0, str_size - name);
			sym_add(nm, nul ? (size_t)(nul - nm) : str_size - name, elf_get(e + 4, 4, big));
		}
	}
	return 0;
}

// `nm` text: "<hex address> <type letter> <name>" per line; other lines are skipped
static void sym_load_nm(char *text)
{
	for (char *line = strtok(text, "\r\n"); line; line = strtok(NULL, "\r\n"))
	{
		char *end;
		uint32_t addr = (uint32_t)strtoul(line, &end, 16);
		if (end == line || (*end != ' ' && *end != '\t')) {
			continue;
		}
		while (*end == ' ' || *end == '\t') {
			end++;
		}
		if (!*end || (end[1] != ' ' && end[1] != '\t')) {
			continue;
		}
		char *name = end + 2;
		while (*name == ' ' || *name == '\t') {
			name++;
		}
		sym_add(name, strcspn(name, " \t"), addr);
	}
}

uint8_t kit_sym_load(const char *path)
{
	FILE *f = fopen(path, "rb");
	if (!f) {
		warning("kit_prof: cannot open symbol file '%s'\n", path);
		return 1;
	}
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	uint8_t *d = n > 0 ? malloc(n + 1) : NULL;
	if (!d || fread(d, 1, n, f) != (size_t)n) {
		fclose(f);
		free(d);
		warning("kit_prof: cannot read symbol file '%s'\n", path);
		return 1;
	}
	fclose(f);
	d[n] = 0;
	uint32_t before = num_syms;
	uint8_t err = 0;
	if (n >= 4 && !memcmp(d, "\x7f" "ELF", 4)) {
		err = sym_load_elf(d, n);
	} else {
		sym_load_nm((char *)d);
	}
	free(d);
	if (err || num_syms == before) {
		warning("kit_prof: no symbols in '%s'\n", path);
		return 1;
	}
	char line[1200];
	snprintf(line, sizeof(line), "KIT SYM file=%s symbols=%u", path, num_syms - before);
	kit_emit_line(line);
	return 0;
}

// See kit_prof.h. Hex: optional 0x or $; a token that starts with a letter or '_' is a symbol when the
// table has it (so bare hex such as "a1b2" keeps working), else hex if it is all hex digits.
uint8_t kit_addr_parse(const char *tok, uint32_t *out)
{
	const char *p = tok;
	if (*p == '$') {
		p++;
	}
	char *end;
	uint8_t named = (*tok >= 'A' && *tok <= 'Z') || (*tok >= 'a' && *tok <= 'z') || *tok == '_' || *tok == '.';
	if (named && num_syms) {
		size_t len = strcspn(tok, "+");
		uint32_t off = 0;
		if (tok[len]) {
			off = (uint32_t)strtoul(tok + len + 1, &end, 16);
			if (end == tok + len + 1 || *end) {
				warning("kit_prof: bad offset in '%s' (name+hex)\n", tok);
				return 1;
			}
		}
		int32_t found = -1;
		for (uint32_t i = 0; i < num_syms; i++) {
			if (strlen(syms[i].name) == len && !memcmp(syms[i].name, tok, len)) {
				if (found >= 0 && syms[found].addr != syms[i].addr) {
					warning("kit_prof: symbol '%.*s' has several addresses (%X, %X)\n", (int)len, tok,
						syms[found].addr, syms[i].addr);
					return 1;
				}
				found = i;
			}
		}
		if (found >= 0) {
			*out = syms[found].addr + off;
			return 0;
		}
	}
	uint32_t v = (uint32_t)strtoul(p, &end, 16);
	if (end == p || *end) {
		warning(num_syms ? "kit_prof: unknown symbol or bad address '%s'\n"
			: "kit_prof: bad address '%s' (names need --sym FILE)\n", tok);
		return 1;
	}
	*out = v;
	return 0;
}

// ===========================================================================
// FEATURE E: odd-address check (--odd-check; see kit_prof.h).
// ===========================================================================
//
// The interpreter calls 16-bit accesses through one function pointer per 64 KB bank of the context. Arming
// puts wrappers there that look at bit 0 and call the original, so a run without the option is unchanged.

struct m68k_context *kit_odd_m68k;

static uint8_t *odd_seen;             // one bit per even PC
static uint32_t odd_pcs;
static uint64_t odd_accesses;
static uint32_t odd_pc;               // the instruction being executed
static uint16_t odd_opcode;
// its first odd access, printed when the instruction is over (a long is two accesses)
static uint32_t odd_addr;
static uint8_t odd_count, odd_size;   // odd_count: accesses seen so far, up to 2
static uint8_t odd_kind;
enum {ODD_READ, ODD_WRITE, ODD_FETCH};
static const char *odd_kind_names[] = {"read", "write", "fetch"};

// the last symbol at or before addr, as " <name>+<hex>"; empty without --sym
static void sym_format(uint32_t addr, char *out, size_t size)
{
	const kit_sym *best = NULL;
	for (uint32_t i = 0; i < num_syms; i++) {
		if (syms[i].addr <= addr && (!best || syms[i].addr > best->addr)) {
			best = syms + i;
		}
	}
	*out = 0;
	if (best) {
		snprintf(out, size, " %s+%x", best->name, addr - best->addr);
	}
}

static void odd_flush(void)
{
	if (!odd_count) {
		return;
	}
	odd_count = 0;
	odd_accesses++;
	uint32_t bit = odd_pc >> 1;
	if (odd_seen[bit >> 3] & 1 << (bit & 7)) {
		return;
	}
	odd_seen[bit >> 3] |= 1 << (bit & 7);
	odd_pcs++;
	char sym[1024], line[1200];
	sym_format(odd_pc, sym, sizeof(sym));
	snprintf(line, sizeof(line), "KIT ODD frame=%u pc=%x addr=%x size=%u %s%s", kit_cur_frame, odd_pc, odd_addr,
		odd_size, odd_kind_names[odd_kind], sym);
	kit_emit_line(line);
}

void kit_odd_step(uint32_t pc, uint16_t opcode)
{
	odd_flush();
	odd_pc = pc & 0xFFFFFF;
	odd_opcode = opcode;
}

uint32_t kit_odd_finish(void)
{
	static uint8_t done;
	if (kit_odd_m68k && !done) {
		done = 1;
		odd_flush();
		char line[96];
		snprintf(line, sizeof(line), "KIT ODD total pcs=%u accesses=%llu", odd_pcs, (unsigned long long)odd_accesses);
		kit_emit_line(line);
	}
	return odd_pcs;
}

#ifdef NEW_CORE
static interp_read_16 odd_read16[256];
static interp_write_16 odd_write16[256];

// Word instructions whose two operands can be neighbours of the same kind; any other neighbour is a long's half
static uint8_t odd_two_words(uint16_t op)
{
	return (op & 0xFBC0) == 0x4880                                   // movem.w
		|| (op & 0xF1F8) == 0xB148                                   // cmpm.w
		|| (op & 0xF1F8) == 0xD148 || (op & 0xF1F8) == 0x9148        // addx.w, subx.w -(An),-(An)
		|| op == 0x4E73 || op == 0x4E77;                             // rte, rtr: SR/CCR word, then the PC
}

static void odd_access(uint32_t address, uint8_t kind)
{
	if (odd_pc & 1) {
		return;
	}
	if (!odd_count) {
		odd_count = 1;
		odd_addr = address;
		odd_size = 16;
		odd_kind = kind;
	} else if (odd_count == 1) {
		odd_count = 2;
		if (kind == odd_kind && !odd_two_words(odd_opcode)) {
			if (address == ((odd_addr + 2) & 0xFFFFFF)) {
				odd_size = 32;
			} else if (address == ((odd_addr - 2) & 0xFFFFFF)) { // pushes write the low word first
				odd_size = 32;
				odd_addr = address;
			}
		}
	}
}

static uint16_t odd_read_16(uint32_t address, void *vcontext, void *data)
{
	if (address & 1) {
		m68k_context *context = vcontext;
		// a prefetch reads at the PC; no operand of an instruction at an even PC is there
		odd_access(address, address == (context->pc & 0xFFFFFF) ? ODD_FETCH : ODD_READ);
	}
	return odd_read16[address >> 16](address, vcontext, data);
}

static void odd_write_16(uint32_t address, void *vcontext, uint16_t value, void *data)
{
	if (address & 1) {
		odd_access(address, ODD_WRITE);
	}
	odd_write16[address >> 16](address, vcontext, value, data);
}
#endif

static void odd_at_exit(void)
{
	kit_odd_finish();
}

uint8_t kit_odd_arm(void)
{
#ifndef NEW_CORE
	warning("kit_prof: --odd-check needs the interpreter core (this build uses the x86 JIT)\n");
	return 1;
#else
	if (!prof_m68k) {
		warning("kit_prof: --odd-check needs a Mega Drive ROM\n");
		return 1;
	}
	odd_seen = calloc(0x1000000 >> 4, 1);
	if (!odd_seen) {
		warning("kit_prof: --odd-check: out of memory\n");
		return 1;
	}
	for (int i = 0; i < 256; i++) {
		odd_read16[i] = prof_m68k->read16[i];
		prof_m68k->read16[i] = odd_read_16;
		odd_write16[i] = prof_m68k->write16[i];
		prof_m68k->write16[i] = odd_write_16;
	}
	atexit(odd_at_exit); // a freeze or a closed window does not pass through kit_run.c's finish()
	kit_odd_m68k = prof_m68k;
	return 0;
#endif
}
