// See kit_script.h. Frame-scripted input and screenshots.

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kit_script.h"
#include "kit_prof.h"
#include "blastem.h"
#include "system.h"
#include "io.h"
#include "paths.h"

// script paths may be absolute: leave room for deep directories
#define KIT_SCRIPT_TEXT_LEN 1024
#define KIT_SCRIPT_LINE_LEN (KIT_SCRIPT_TEXT_LEN + 256)

enum {
	KS_DOWN,
	KS_UP,
	KS_SHOT,
	KS_BURST,
	KS_LOG,
	KS_VDUMP,
	KS_RDUMP,
	KS_CMD,
	KS_EXPECT,
	KS_EXIT
};

#define KIT_SCRIPT_MAX_ANCHORS 64

typedef struct {
	uint32_t frame;
	uint32_t count;
	uint16_t buttons;
	uint8_t  kind;
	uint8_t  port;
	uint8_t  section;  // 0: absolute frame; n: relative to anchor n-1
	uint8_t  seen;     // expect: a KDEBUG line contained the text
	char     text[KIT_SCRIPT_TEXT_LEN];
} kit_action;

static kit_action *actions;
static uint32_t num_actions;
static uint32_t next_action;
// anchors fire in file order; anchor n arms once anchor n-1 has fired
static uint32_t num_anchors, anchors_fired, num_expects;
static uint32_t anchor_start[KIT_SCRIPT_MAX_ANCHORS];  // first action of the anchor's section
static uint32_t anchor_base[KIT_SCRIPT_MAX_ANCHORS];
static int32_t  anchor_shift[KIT_SCRIPT_MAX_ANCHORS];  // "anchor <text> +N|-N"
static char     anchor_text[KIT_SCRIPT_MAX_ANCHORS][KIT_SCRIPT_TEXT_LEN];
static uint8_t  script_ended;

static uint32_t script_frame_now;
static uint32_t script_last_boundary = 0xFFFFFFFFu;
static char    *script_path;

// "scriptend hold": pause once the frame of the last action (the last frame of a burst) has been
// emulated, so the log, the VRAM hashes and the profiler rows end at a fixed frame
static uint8_t  hold_at_end;
static uint32_t hold_tail;      // frames to keep emulating after the last one before pausing
static uint8_t  held;           // this script has already paused once
static uint32_t hold_frame;     // last frame the script captures or acts on (absolute)

static void kit_script_apply_due(void);

static void (*capture_shot)(char *path);
static void (*capture_burst)(char *prefix, uint32_t count);

uint8_t kit_logframes;
void (*kit_script_cmd_hook)(const char *line);
void (*kit_script_exit_hook)(int code, uint32_t frame);
void (*kit_frame_hook)(uint32_t finished_frame);
void (*kit_kdebug_hook)(const char *msg, uint32_t frame);
uint8_t kit_display_watch, kit_display_seen;
char *kit_out_dir;

char *kit_out_path(const char *path)
{
	if (!kit_out_dir || !path || !*path || is_absolute_path((char *)path)) {
		return strdup(path ? path : "");
	}
	return path_append(kit_out_dir, path);
}

static const char *button_names[NUM_GAMEPAD_BUTTONS] = {
	[DPAD_UP] = "up", [DPAD_DOWN] = "down", [DPAD_LEFT] = "left", [DPAD_RIGHT] = "right",
	[BUTTON_A] = "a", [BUTTON_B] = "b", [BUTTON_C] = "c", [BUTTON_START] = "start",
	[BUTTON_X] = "x", [BUTTON_Y] = "y", [BUTTON_Z] = "z", [BUTTON_MODE] = "mode"
};

uint8_t kit_parse_button(const char *name)
{
	for (uint8_t button = DPAD_UP; button < NUM_GAMEPAD_BUTTONS; button++)
	{
		if (button_names[button] && !strcmp(button_names[button], name)) {
			return button;
		}
	}
	return BUTTON_INVALID;
}

void kit_script_set_capture(void (*shot)(char *path), void (*burst)(char *prefix, uint32_t count))
{
	capture_shot = shot;
	capture_burst = burst;
}

void kit_script_set_logframes(uint8_t on)
{
	kit_logframes = on;
}

void kit_script_report_frame(void)
{
	char line[64];
	snprintf(line, sizeof(line), "KIT FRAME frame=%u", script_frame_now);
	kit_emit_line(line);
}

static void script_free(void)
{
	free(actions);
	actions = NULL;
	free(script_path);
	script_path = NULL;
	num_actions = 0;
	next_action = 0;
	num_anchors = anchors_fired = num_expects = 0;
	script_ended = 0;
	held = 0;
	hold_frame = 0;
}

void kit_script_set_hold(uint8_t on, uint32_t tail_frames)
{
	hold_at_end = on ? 1 : 0;
	hold_tail = on ? tail_frames : 0;
}

void kit_script_resume(void)
{
	if (current_system && current_system->paused) {
		current_system->paused = 0;
		char line[64];
		snprintf(line, sizeof(line), "KIT RESUME frame=%u", script_frame_now);
		kit_emit_line(line);
	}
}

static char *trim(char *s)
{
	while (*s == ' ' || *s == '\t' || *s == '\r') {
		s++;
	}
	char *end = s + strlen(s);
	while (end > s && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
		end--;
	}
	*end = 0;
	return s;
}

static void script_error(const char *path, uint32_t lineno, const char *msg)
{
	char line[KIT_SCRIPT_LINE_LEN];
	snprintf(line, sizeof(line), "KIT SCRIPT error file=%s line=%u %s", path, lineno, msg);
	kit_emit_line(line);
	script_free();
}

// Parse "a" / "up,a" into a mask over the gamepad button enum. Returns 0 on an unknown name.
static uint8_t parse_buttons(const char *spec, uint16_t *mask)
{
	char buf[64];
	if (strlen(spec) >= sizeof(buf)) {
		return 0;
	}
	strcpy(buf, spec);
	*mask = 0;
	for (char *tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		uint8_t button = kit_parse_button(tok);
		if (button == BUTTON_INVALID) {
			return 0;
		}
		*mask |= 1u << button;
	}
	return *mask != 0;
}

static kit_action *push_action(uint32_t *cap)
{
	if (num_actions == *cap) {
		*cap = *cap ? *cap * 2 : 64;
		actions = realloc(actions, *cap * sizeof(kit_action));
	}
	kit_action *a = &actions[num_actions++];
	memset(a, 0, sizeof(*a));
	return a;
}

// Parse one file and append its actions. Returns 0 on success; on an error it has printed the
// "KIT SCRIPT error" line and freed the script.
static uint8_t parse_file(const char *path, uint32_t *cap, uint32_t *prev_frame, uint32_t *section_start, uint32_t *lineno_out)
{
	FILE *f = fopen(path, "r");
	if (!f) {
		char line[KIT_SCRIPT_LINE_LEN];
		snprintf(line, sizeof(line), "KIT SCRIPT error file=%s cannot open", path);
		kit_emit_line(line);
		script_free();
		return 1;
	}
	char raw[KIT_SCRIPT_LINE_LEN];
	uint32_t lineno = 0;
	while (fgets(raw, sizeof(raw), f))
	{
		lineno++;
		char *line = trim(raw);
		if (!*line || *line == '#') {
			continue;
		}
		if (!strncmp(line, "anchor", 6) && (line[6] == ' ' || line[6] == '\t')) {
			char *text = trim(line + 6);
			// optional trailing shift: "anchor <text> +N" / "-N"
			int32_t shift = 0;
			char *sp = strrchr(text, ' ');
			char *tab = strrchr(text, '\t');
			if (tab && (!sp || tab > sp)) {
				sp = tab;
			}
			if (sp && (sp[1] == '+' || sp[1] == '-') && sp[2]) {
				char *endp;
				long v = strtol(sp + 1, &endp, 10);
				if (!*endp) {
					shift = (int32_t)v;
					*sp = 0;
					text = trim(text);
				}
			}
			if (num_anchors == KIT_SCRIPT_MAX_ANCHORS || !*text || strlen(text) >= KIT_SCRIPT_TEXT_LEN) {
				fclose(f);
				script_error(path, lineno, "expected 'anchor <text> [+N|-N]' (at most 64 anchors)");
				return 1;
			}
			anchor_start[num_anchors] = num_actions;
			anchor_shift[num_anchors] = shift;
			snprintf(anchor_text[num_anchors], sizeof(anchor_text[0]), "%s", text);
			num_anchors++;
			*section_start = num_actions;
			*prev_frame = 0;
			continue;
		}
		char *frame_tok = strtok(line, " \t");
		char *verb = strtok(NULL, " \t");
		if (!frame_tok || !verb) {
			fclose(f);
			script_error(path, lineno, "expected '<frame> <action> ...'");
			return 1;
		}
		char *endp;
		unsigned long frame = strtoul(frame_tok, &endp, 10);
		if (*endp || endp == frame_tok) {
			fclose(f);
			script_error(path, lineno, "frame is not a decimal number");
			return 1;
		}
		if (num_actions > *section_start && frame < *prev_frame) {
			fclose(f);
			script_error(path, lineno, "frames must be non-decreasing");
			return 1;
		}
		*prev_frame = (uint32_t)frame;
		uint8_t section = (uint8_t)num_anchors;

		if (!strcmp(verb, "down") || !strcmp(verb, "up") || !strcmp(verb, "press")) {
			char *port = strtok(NULL, " \t");
			char *buttons = strtok(NULL, " \t");
			char *len = verb[0] == 'p' ? strtok(NULL, " \t") : NULL;
			uint16_t mask;
			if (!port || !buttons || (verb[0] == 'p' && (!len || atoi(len) <= 0))) {
				fclose(f);
				script_error(path, lineno, verb[0] == 'p' ? "expected '<frame> press <port> <buttons> <frames>'"
					: "expected '<frame> down|up <port> <buttons>'");
				return 1;
			}
			if (!parse_buttons(buttons, &mask)) {
				fclose(f);
				script_error(path, lineno, "unknown button name");
				return 1;
			}
			kit_action *a = push_action(cap);
			a->frame = (uint32_t)frame;
			a->kind = verb[0] == 'u' ? KS_UP : KS_DOWN;
			a->port = (uint8_t)atoi(port);
			a->buttons = mask;
			a->section = section;
			snprintf(a->text, sizeof(a->text), "%s", buttons);
			if (verb[0] == 'p') {
				// the release goes in frame order (load_files sorts each section)
				kit_action *up = push_action(cap);
				*up = actions[num_actions - 2];
				up->kind = KS_UP;
				up->frame = (uint32_t)frame + (uint32_t)atoi(len);
			}
		} else if (!strcmp(verb, "shot") || !strcmp(verb, "log") || !strcmp(verb, "vramdump")
			|| !strcmp(verb, "ramdump") || !strcmp(verb, "cmd") || !strcmp(verb, "expect")) {
			char *rest = strtok(NULL, "");
			rest = rest ? trim(rest) : NULL;
			if (!rest || !*rest || strlen(rest) >= KIT_SCRIPT_TEXT_LEN) {
				fclose(f);
				script_error(path, lineno, "expected '<frame> shot|log|vramdump|ramdump|cmd|expect <text>'");
				return 1;
			}
			if (verb[0] == 'c' && (!strncmp(rest, "script", 6) && (!rest[6] || rest[6] == ' ' || rest[6] == '\t'))) {
				fclose(f);
				script_error(path, lineno, "'cmd script' is not allowed (use --script)");
				return 1;
			}
			kit_action *a = push_action(cap);
			a->frame = (uint32_t)frame;
			a->kind = verb[0] == 's' ? KS_SHOT : verb[0] == 'l' ? KS_LOG : verb[0] == 'v' ? KS_VDUMP
				: verb[0] == 'r' ? KS_RDUMP : verb[0] == 'c' ? KS_CMD : KS_EXPECT;
			a->section = section;
			if (a->kind == KS_SHOT || a->kind == KS_VDUMP || a->kind == KS_RDUMP) {
				char *out = kit_out_path(rest);
				snprintf(a->text, sizeof(a->text), "%s", out);
				free(out);
			} else {
				snprintf(a->text, sizeof(a->text), "%s", rest);
			}
			if (a->kind == KS_EXPECT) {
				num_expects++;
			}
		} else if (!strcmp(verb, "burst")) {
			char *count = strtok(NULL, " \t");
			char *prefix = strtok(NULL, "");
			prefix = prefix ? trim(prefix) : NULL;
			if (!count || !prefix || !*prefix || atoi(count) <= 0 || strlen(prefix) >= KIT_SCRIPT_TEXT_LEN) {
				fclose(f);
				script_error(path, lineno, "expected '<frame> burst <count> <prefix>'");
				return 1;
			}
			kit_action *a = push_action(cap);
			a->frame = (uint32_t)frame;
			a->kind = KS_BURST;
			a->count = (uint32_t)atoi(count);
			a->section = section;
			char *out = kit_out_path(prefix);
			snprintf(a->text, sizeof(a->text), "%s", out);
			free(out);
		} else if (!strcmp(verb, "exit")) {
			char *code = strtok(NULL, " \t");
			long n = code ? strtol(code, &endp, 10) : 0;
			if (code && (*endp || n < 0 || n > 99)) {
				fclose(f);
				script_error(path, lineno, "expected '<frame> exit [0-99]'");
				return 1;
			}
			kit_action *a = push_action(cap);
			a->frame = (uint32_t)frame;
			a->kind = KS_EXIT;
			a->count = (uint32_t)n;
			a->section = section;
		} else {
			fclose(f);
			script_error(path, lineno, "unknown action");
			return 1;
		}
	}
	fclose(f);
	*lineno_out = lineno;
	return 0;
}

uint8_t kit_script_load_files(const char **paths, uint32_t num_paths)
{
	script_free();
	if (!num_paths || !paths[0] || !*paths[0]) {
		return 0;
	}
	// several files run as one script, in order (as if concatenated)
	size_t len = 1;
	for (uint32_t i = 0; i < num_paths; i++) {
		len += strlen(paths[i]) + 1;
	}
	script_path = malloc(len);
	script_path[0] = 0;
	for (uint32_t i = 0; i < num_paths; i++) {
		if (i) {
			strcat(script_path, ",");
		}
		strcat(script_path, paths[i]);
	}

	uint32_t lineno = 0, cap = 0, prev_frame = 0, section_start = 0;
	for (uint32_t i = 0; i < num_paths; i++) {
		if (parse_file(paths[i], &cap, &prev_frame, &section_start, &lineno)) {
			return 1;
		}
	}
	const char *path = script_path;

	if (!num_actions) {
		script_error(path, lineno, "no actions");
		return 1;
	}
	// stable sort by frame within each section ("press" releases are out of order)
	for (uint32_t i = 1; i < num_actions; i++) {
		kit_action tmp = actions[i];
		uint32_t j = i;
		while (j > 0 && actions[j - 1].section == tmp.section && actions[j - 1].frame > tmp.frame) {
			actions[j] = actions[j - 1];
			j--;
		}
		if (j != i) {
			actions[j] = tmp;
		}
	}
	uint32_t absolute = num_anchors ? anchor_start[0] : num_actions;

	char line[KIT_SCRIPT_LINE_LEN];
	snprintf(line, sizeof(line), "KIT SCRIPT loaded file=%s actions=%u absolute=%u anchor=%s now=%u",
		path, num_actions, absolute, num_anchors ? anchor_text[0] : "-", script_frame_now);
	kit_emit_line(line);
	if (script_last_boundary == 0xFFFFFFFFu) {
		// loaded before the first instruction (BLASTEM_CTRL_INIT): frame-0 actions are on time
		kit_script_apply_due();
	} else if (absolute && actions[0].frame <= script_frame_now) {
		snprintf(line, sizeof(line), "KIT SCRIPT warn first=%u already passed (now=%u) -- not reproducible",
			actions[0].frame, script_frame_now);
		kit_emit_line(line);
	}
	return 0;
}

uint8_t kit_script_load(const char *path)
{
	return kit_script_load_files(&path, 1);
}

void kit_script_delete_outputs(void)
{
	char buf[KIT_SCRIPT_TEXT_LEN + 16];
	for (uint32_t i = 0; i < num_actions; i++) {
		if (actions[i].kind == KS_SHOT) {
			remove(actions[i].text);
		} else if (actions[i].kind == KS_BURST) {
			for (uint32_t n = 0; n < actions[i].count; n++) {
				snprintf(buf, sizeof(buf), "%s%05u.png", actions[i].text, n);
				remove(buf);
			}
		}
	}
}

uint8_t kit_script_finished(uint32_t *last_frame)
{
	*last_frame = hold_frame;
	return num_actions && script_ended;
}

void kit_script_kdebug(const char *msg, uint32_t frame)
{
	if (kit_kdebug_hook) {
		kit_kdebug_hook(msg, frame);
	}
	if (num_expects) {
		for (uint32_t i = next_action; i < num_actions; i++) {
			if (actions[i].kind == KS_EXPECT && !actions[i].seen && strstr(msg, actions[i].text)) {
				actions[i].seen = 1;
			}
		}
	}
	if (anchors_fired >= num_anchors || !strstr(msg, anchor_text[anchors_fired])) {
		return;
	}
	uint32_t n = anchors_fired++;
	anchor_base[n] = frame;
	char line[KIT_SCRIPT_LINE_LEN];
	snprintf(line, sizeof(line), "KIT SCRIPT anchor frame=%u text=%s dropped=%u",
		frame, anchor_text[n], anchor_start[n] > next_action ? anchor_start[n] - next_action : 0);
	kit_emit_line(line);
	if (next_action < anchor_start[n]) {
		next_action = anchor_start[n];
	}
}

static void apply_pad(kit_action *a)
{
	if (!current_system) {
		return;
	}
	for (uint8_t button = DPAD_UP; button < NUM_GAMEPAD_BUTTONS; button++)
	{
		if (!(a->buttons & (1u << button))) {
			continue;
		}
		if (a->kind == KS_DOWN) {
			if (current_system->gamepad_down) {
				current_system->gamepad_down(current_system, a->port, button);
			}
		} else if (current_system->gamepad_up) {
			current_system->gamepad_up(current_system, a->port, button);
		}
	}
}

static void apply_action(kit_action *a, uint32_t target)
{
	char line[KIT_SCRIPT_LINE_LEN];
	uint32_t last = target + (a->kind == KS_BURST ? a->count - 1 : 0);
	if (last > hold_frame) {
		hold_frame = last;
	}
	switch (a->kind)
	{
	case KS_DOWN:
	case KS_UP:
		apply_pad(a);
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u %s %u %s",
			script_frame_now, target, a->kind == KS_DOWN ? "down" : "up", a->port, a->text);
		break;
	case KS_SHOT:
		if (capture_shot) {
			capture_shot(strdup(a->text));
		}
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u shot %s",
			script_frame_now, target, a->text);
		break;
	case KS_BURST:
		if (capture_burst) {
			capture_burst(strdup(a->text), a->count);
		}
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u burst %u %s",
			script_frame_now, target, a->count, a->text);
		break;
	case KS_VDUMP:
		// taken at the end of this frame: the same state as its KIT VHASH line and its shot
		kit_prof_request_vramdump(a->text);
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u vramdump %s",
			script_frame_now, target, a->text);
		break;
	case KS_RDUMP:
		// the same frame boundary as vramdump: the end of this frame
		kit_prof_request_ramdump(a->text);
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u ramdump %s",
			script_frame_now, target, a->text);
		break;
	case KS_CMD:
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u cmd %s",
			script_frame_now, target, a->text);
		kit_emit_line(line);
		if (kit_script_cmd_hook) {
			kit_script_cmd_hook(a->text);
		}
		return;
	case KS_EXPECT:
		// "by <frame>": a KDEBUG line from any frame before this one
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u expect %s %s",
			script_frame_now, target, a->seen ? "ok" : "fail", a->text);
		kit_emit_line(line);
		if (!a->seen && kit_script_exit_hook) {
			kit_script_exit_hook(100, script_frame_now);
		}
		return;
	case KS_EXIT:
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u exit %u",
			script_frame_now, target, a->count);
		kit_emit_line(line);
		// at the end of this frame, after its shots
		if (kit_script_exit_hook) {
			kit_script_exit_hook((int)a->count, script_frame_now);
		}
		return;
	default:
		snprintf(line, sizeof(line), "KIT SCRIPT frame=%u at=%u log %s",
			script_frame_now, target, a->text);
		break;
	}
	kit_emit_line(line);
}

// Apply every action due by script_frame_now; print "end" after the last one.
static void kit_script_apply_due(void)
{
	if (script_ended || !num_actions) {
		return;
	}
	while (next_action < num_actions)
	{
		kit_action *a = &actions[next_action];
		uint32_t target;
		if (!a->section) {
			target = a->frame;
		} else if (a->section > anchors_fired) {
			break;
		} else {
			int64_t t = (int64_t)anchor_base[a->section - 1] + anchor_shift[a->section - 1] + a->frame;
			target = t < 0 ? 0 : (uint32_t)t;
		}
		if (target > script_frame_now) {
			break;
		}
		apply_action(a, target);
		next_action++;
	}
	if (next_action >= num_actions) {
		script_ended = 1;
		char line[KIT_SCRIPT_LINE_LEN];
		snprintf(line, sizeof(line), "KIT SCRIPT end frame=%u actions=%u file=%s",
			script_frame_now, num_actions, script_path ? script_path : "");
		kit_emit_line(line);
	}
}

void kit_script_frame(uint32_t finished_frame)
{
	if (finished_frame == script_last_boundary) {
		return;
	}
	script_last_boundary = finished_frame;
	script_frame_now = finished_frame + 1;
	kit_script_apply_due();
	// Hold: the frame that just finished is the script's last one, its shot is written (the frame
	// was pushed before this hook ran) and its KIT VHASH / KIT PROF lines are out (kit_prof_frame
	// runs first). Pause through the same path as the UI's pause: the control socket stays live in
	// the paused loop, and "resume" continues.
	if (hold_at_end && script_ended && !held && finished_frame >= hold_frame + hold_tail && current_system) {
		held = 1;
		char line[64];
		snprintf(line, sizeof(line), "KIT SCRIPT hold frame=%u", finished_frame);
		kit_emit_line(line);
		if (!current_system->paused) {
			current_system->paused = 1;
			system_request_exit(current_system, 0);
		}
	}
	if (kit_frame_hook) {
		kit_frame_hook(finished_frame);
	}
}
