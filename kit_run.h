#ifndef KIT_RUN_H_
#define KIT_RUN_H_

// Command-line test runs: --headless, --timeout, --script, exit codes, --bench, ... (blastem --help).
// Without these options nothing here changes what the emulator does or prints.

#include <stdint.h>
#include "pixel.h"

extern uint8_t kit_headless;

// Before anything else in main: --help, --send (both exit), and whether --headless is given.
void kit_run_prescan(int argc, char **argv);
void kit_run_print_help(void);
// argv[i] starts with "--": parse it, return how many following arguments it used. Exits 125 on errors.
int kit_run_parse(int argc, char **argv, int i);
// After the options, before render_init. rom is NULL without a ROM; b_mode is -b.
void kit_run_setup(const char *rom, uint8_t b_mode);
// --sram: 0 keep (BlastEm's save folder), 1 none (no load, no write), 2 dir (*dir).
uint8_t kit_run_sram(const char **dir);
// After BLASTEM_CTRL_INIT / --init ran, before the first instruction: loads --script files.
void kit_run_start(void);

// From the paused loop: headless without --ctrl cannot be resumed, so a pause ("scriptend hold",
// "pause") ends the run (exit 0, or the code already requested).
void kit_run_paused(void);
// From the debugger, at the end of its input: without a window (--headless, -b) the run ends, exit 101.
void kit_run_debugger_eof(void);
// From the renderer: a frame (for --snap-stable) and a screenshot that could not be written.
void kit_run_frame_pixels(pixel_t *buffer, int width, int height, int pitch);
void kit_run_capture_failed(const char *path);

#endif //KIT_RUN_H_
