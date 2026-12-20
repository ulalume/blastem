#ifndef KIT_SCRIPT_H_
#define KIT_SCRIPT_H_

// Frame-scripted input. Pad changes and screenshots are keyed to
// the emulated video-frame counter instead of host wall-clock, so the same script replayed on
// the same ROM produces byte-identical PNGs. Driven over the control socket (ctrl_fifo.c:
// "script <path>", "frame", "logframes on|off").
//
// Script file: one action per line, "#" comments and blank lines ignored.
//
//   <frame> down <port> <buttons>    press (buttons: comma-separated, e.g. "a" or "up,a")
//   <frame> up <port> <buttons>      release
//   <frame> shot <path>              save the frame rendered as <frame>
//   <frame> burst <count> <prefix>   save <count> consecutive frames from <frame>
//   <frame> log <text>               echo "KIT SCRIPT frame=<N> ... log <text>"
//   <frame> vramdump <path>          KITVDMP1 snapshot of the end of <frame> (the state its KIT VHASH
//                                    line hashes and its shot shows); one per frame
//   <frame> ramdump <path>           KITRDMP1 work RAM + 68K registers at the end of <frame> (interpreter core)
//   <frame> press <port> <buttons> <n>  down now, up n frames later
//   <frame> cmd <command>            run a control command (ctrl_fifo.c); "0 cmd" runs before reset
//   <frame> expect <text>            fail (exit 100) unless a KDEBUG line before <frame> contained <text>
//   <frame> exit [n]                 end the run with code n (default 0) at the end of <frame>
//   anchor <text> [+N|-N]            re-origin the frames BELOW this line on the frame in which
//                                    the ROM's KDEBUG output first contains <text> (plus N)
//
// Several anchors fire in order: each one is looked for once the one above it has fired, and
// actions above it still pending then are dropped. Several files (--script, repeated) load as one
// script, as if concatenated. CRLF line ends are accepted.
//
// <frame> counts video frames since reset and must be non-decreasing within its section; equal
// frames run in file order. Lines above an "anchor" are absolute and exist to reach the anchor;
// any of them still pending when the anchor fires are dropped. An action whose frame has already
// passed when the script loads fires at once and reports "KIT SCRIPT warn" -- that run is no
// longer reproducible. A script loaded before the first instruction (BLASTEM_CTRL_INIT) is never
// late: its frame-0 actions apply before frame 0 is emulated.
//
// "scriptend hold [T]" (kit_script_set_hold): once the last action has run and the last frame it
// captures (a shot's frame, a burst's last frame) plus T more frames (default 0) have been
// emulated, print "KIT SCRIPT hold frame=<N>" and pause; "resume" continues. The log then ends at
// frame N on every run, however long the host takes to notice the end.

#include <stdint.h>

// Parse one gamepad button name ("up", "a", "start", ...). BUTTON_INVALID when unknown.
uint8_t kit_parse_button(const char *name);

// Load (and replace) the pending script. A null/empty path clears it. Returns 0 on success.
uint8_t kit_script_load(const char *path);
uint8_t kit_script_load_files(const char **paths, uint32_t num_paths);

// Delete the PNGs the loaded script's shot/burst actions will write.
void kit_script_delete_outputs(void);

// Nonzero once every action has run; *last_frame = the last frame the script acts on or captures.
uint8_t kit_script_finished(uint32_t *last_frame);

// --out DIR: relative capture paths resolve against it. kit_out_path returns a malloc'd path.
extern char *kit_out_dir;
char *kit_out_path(const char *path);

// Set by the front end: run a "cmd" action, end the run (exit/expect), and a hook called after
// kit_script_frame's own work at every frame end.
extern void (*kit_script_cmd_hook)(const char *line);
extern void (*kit_script_exit_hook)(int code, uint32_t frame);
extern void (*kit_frame_hook)(uint32_t finished_frame);
extern void (*kit_kdebug_hook)(const char *msg, uint32_t frame);
// --snap-stable: while kit_display_watch is set, the VDP sets kit_display_seen at each active line with display on.
extern uint8_t kit_display_watch, kit_display_seen;

// Per-frame hook, called from vdp_update_per_frame_debug() with the frame that just finished.
void kit_script_frame(uint32_t finished_frame);

// KDEBUG hook, called from vdp.c with each completed ROM message: arms the anchor.
void kit_script_kdebug(const char *msg, uint32_t frame);

// Emit "KIT FRAME frame=<N>" for the frame currently being rendered.
void kit_script_report_frame(void);

// Append " @f<N>" to KDEBUG MESSAGE lines (vdp.c) so ROM output carries the frame it came from;
// 2: " @f<N>c<cycle>", the 68K cycle since power-on (kit_abs_cycle68k).
void kit_script_set_logframes(uint8_t on);
extern uint8_t kit_logframes;

// Sticky "scriptend hold [tail]|run" setting (default run). See above.
void kit_script_set_hold(uint8_t on, uint32_t tail_frames);

// Leave a pause (a "scriptend hold" or a "pause" command): prints "KIT RESUME frame=<N>".
void kit_script_resume(void);

// Supply the screenshot entry points. Called from ctrl_fifo.c: render_save_screenshot lives in
// the SDL/fbdev renderers, which the core-only link (libblastem) does not have.
void kit_script_set_capture(void (*shot)(char *path), void (*burst)(char *prefix, uint32_t count));

#endif //KIT_SCRIPT_H_
