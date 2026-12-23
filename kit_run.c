// See kit_run.h. Fork addition (public domain, COPYING.fork).

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>

#include "kit_run.h"
#include "kit_script.h"
#include "kit_prof.h"
#include "ctrl_fifo.h"
#include "render.h"
#include "util.h"
#include "paths.h"
#include "png.h"
#include "net.h"
#include "terminal.h"
#include "blastem.h"

#ifdef _WIN32
#include <winsock2.h>
#include <afunix.h>
#include <direct.h>
#define getcwd _getcwd
#else
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

#define EXIT_SCRIPT 100
#define EXIT_FREEZE 101
#define EXIT_BENCH 102
#define EXIT_ODD 103
#define EXIT_TIMEOUT 124
#define EXIT_USAGE 125

uint8_t kit_headless;

static uint8_t active;               // any run option given
static uint32_t timeout_frames, timeout_secs;
static const char **scripts;
static uint32_t num_scripts;
static int32_t tail = 30;
static char *snap_path;
static uint32_t stable_frames = 10;
static char *prof_out, *init_file, *ctrl_path, *bench_path, *sym_path;
static uint8_t bench_write, odd_check, no_stale_check, sram_mode, sram_set;
static char *sram_dir;

static int pending_code = -1;
static uint32_t pending_frame;
static uint8_t snap_done;

static const char help_text[] =
	"Usage: blastem [OPTIONS] ROMFILE [WIDTH] [HEIGHT]\n"
	"Options:\n"
	"	-h, --help  Print this help text\n"
	"	-r (J|U|E)  Force region to Japan, US or Europe respectively\n"
	"	-m MACHINE  Force emulated machine type to MACHINE. Valid values are:\n"
	"                   sms    - Sega Master System/Mark III\n"
	"                   gg     - Sega Game Gear\n"
	"                   sg     - Sega SG-1000\n"
	"                   sc     - Sega SC-3000\n"
	"                   gen    - Sega Genesis/Megadrive\n"
	"                   32x    - Sega 32X\n"
	"                   pico   - Sega Pico\n"
	"                   copera - Yamaha Copera\n"
	"                   media  - Media Player\n"
	"                   laser  - Pioneer LaserActive (no PAC)\n"
	"	-f          Toggles fullscreen mode\n"
	"	-g          Disable OpenGL rendering\n"
	"	-s FILE     Load a GST format savestate from FILE\n"
	"	-o FILE     Load FILE as a lock-on cartridge\n"
	"	-d          Enter debugger on startup\n"
	"	-n          Disable Z80\n"
	"	-v          Display version number and exit\n"
	"	-l          Log 68K code addresses (useful for assemblers)\n"
	"	-y          Log individual YM-2612 channels to WAVE files\n"
	"   -e FILE     Write hardware event log to FILE\n"
	"\n"
	"Test runs (fork):\n"
	"  --headless            no window, no audio device, no dialogs; emulation at full speed;\n"
	"                        frames still render, so shots work. SRAM starts empty (--sram).\n"
	"                        Without --timeout: --timeout 18000.\n"
	"  --timeout N | Ns      stop after N emulated frames (Ns: N wall-clock seconds); exit 124\n"
	"  --script FILE         frame script, loaded before the first instruction (repeat: run in order)\n"
	"  --out DIR             relative shot/burst/vramdump/ramdump/--snap-stable/--prof-out paths go to DIR;\n"
	"                        the script's shot PNGs are deleted before the run\n"
	"  --tail N              headless: exit N frames after the scripts' last action (default 30)\n"
	"  --snap-stable FILE    save the first frame that stayed identical for K frames, exit 0;\n"
	"                        blank frames (display off or one colour) are not counted\n"
	"  --stable-frames K     K for --snap-stable (default 10)\n"
	"  --prof-out FILE       KIT lines (PROF, VHASH, SCRIPT, ...) to FILE instead of stdout\n"
	"  --init FILE           control commands run before the first instruction (BLASTEM_CTRL_INIT)\n"
	"  --sym FILE            symbol names for prof addresses: the ROM's ELF or nm output\n"
	"  --ctrl PATH           control socket (BLASTEM_CTRL_SOCK); --headless opens one only with\n"
	"                        --ctrl and ignores BLASTEM_CTRL_SOCK (BLASTEM_CTRL_INIT still applies)\n"
	"  --send PATH 'C; C'    send commands to a running instance's socket and exit\n"
	"  --sram none|keep|DIR  none: empty, never written (headless default); keep: save folder\n"
	"                        (window default); DIR: saves in DIR\n"
	"  --bench FILE          compare BENCH key=value lines (and KIT PROF rows as prof.<name>)\n"
	"                        with a baseline: key expected tolerance [agg]; exit 102 when out\n"
	"                        of tolerance, 100 when the baseline or a key is missing\n"
	"  --bench-write         write the measured values into the --bench file instead\n"
	"  --odd-check           report word/long accesses and jumps to odd addresses, an address error on a\n"
	"                        real 68000: KIT ODD, one line per PC; exit 103 if there was any\n"
	"  --no-stale-check      no warning when the ROM is older than its project's sources\n"
	"\n"
	"Frame script lines:\n"
	"  <frame> down|up <port> <buttons>    <frame> press <port> <buttons> <frames>\n"
	"  <frame> shot <file.png>             <frame> burst <count> <prefix>\n"
	"  <frame> log <text>                  <frame> vramdump <file>\n"
	"  <frame> ramdump <file>              <frame> cmd <control command>\n"
	"  <frame> expect <text>\n"
	"  <frame> exit [n]                    anchor <text> [+N|-N]\n"
	"\n"
	"Profiler (control commands: --init file, script 'cmd' lines, --ctrl):\n"
	"  prof func|bracket|lap|count ...  addresses in hex, or with --sym names and name+hex\n"
	"  prof log on   KIT PROF frame=N total=T <name>=<cycles>:<hits> per video frame: row N sums\n"
	"                the hits that closed in frame N, which ends after the last bottom-border line\n"
	"                shown (NTSC, default overscan: line 231, ~3500 cycles after V-Int starts);\n"
	"                a row can hold two game frames' hits, or none\n"
	"  prof hits on [<name>...]  KIT HIT frame=F <name> at=A cycles=C row=R end=E, one line per hit\n"
	"                when it closes: F row it began in, A 68K cycles after row F began (-1: unknown),\n"
	"                R row counting it, E 68K cycle since power-on; names: only those brackets\n"
	"  logframes on|cycles  ' @f<N>' (cycles: ' @f<N>c<E>') after each KDEBUG MESSAGE line\n"
	"\n"
	"A ROM that prints (KDEBUG) exactly 'ROMTEST_EXIT n' (n 0-99) ends a headless run with code n.\n"
	"Exit codes: 0-99 ROMTEST_EXIT or script exit; 100 script failed (parse error, expect, warn,\n"
	"missing file); 101 machine froze, or the debugger was entered and its input (stdin) ended;\n"
	"102 bench out of tolerance; 103 --odd-check found any (replaces the others but 101, 125);\n"
	"124 timeout; 125 usage or I/O.\n";

static void usage_error(const char *fmt, const char *arg)
{
	fprintf(stderr, "blastem: ");
	fprintf(stderr, fmt, arg);
	fprintf(stderr, " (blastem --help)\n");
	exit(EXIT_USAGE);
}

// --send: connect, send each ';'-separated command as a line, close
static int send_commands(const char *path, const char *cmds)
{
	struct sockaddr_un addr;
	memset(&addr, 0, sizeof(addr));
	addr.sun_family = AF_UNIX;
	if (strlen(path) >= sizeof(addr.sun_path)) {
		fprintf(stderr, "blastem: socket path too long (max %d): %s\n", (int)sizeof(addr.sun_path) - 1, path);
		return EXIT_USAGE;
	}
	strcpy(addr.sun_path, path);
	socket_init();
	int fd = socket(AF_UNIX, SOCK_STREAM, 0);
	if (fd < 0 || connect(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
		fprintf(stderr, "blastem: cannot connect to %s (err %d)\n", path, socket_last_error());
		if (fd >= 0) {
			socket_close(fd);
		}
		return EXIT_USAGE;
	}
	char *copy = strdup(cmds);
	for (char *cmd = copy, *next; cmd; cmd = next)
	{
		next = strchr(cmd, ';');
		if (next) {
			*next++ = 0;
		}
		while (*cmd == ' ' || *cmd == '\t') {
			cmd++;
		}
		char *end = cmd + strlen(cmd);
		while (end > cmd && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\r' || end[-1] == '\n')) {
			*--end = 0;
		}
		if (!*cmd) {
			continue;
		}
		*end = '\n';
		size_t len = end - cmd + 1, sent = 0;
		while (sent < len)
		{
			int n = send(fd, cmd + sent, (int)(len - sent), 0);
			if (n <= 0) {
				fprintf(stderr, "blastem: send to %s failed\n", path);
				socket_close(fd);
				free(copy);
				return EXIT_USAGE;
			}
			sent += n;
		}
	}
	free(copy);
	socket_close(fd);
	return 0;
}

void kit_run_prescan(int argc, char **argv)
{
	for (int i = 1; i < argc; i++)
	{
		if (!strcmp(argv[i], "--help")) {
			stdout_available();
			fputs(help_text, stdout);
			exit(0);
		} else if (!strcmp(argv[i], "--send")) {
			if (i + 2 >= argc) {
				usage_error("%s needs a socket path and commands", argv[i]);
			}
			exit(send_commands(argv[i + 1], argv[i + 2]));
		} else if (!strcmp(argv[i], "--headless")) {
			kit_headless = 1;
		}
		if (argv[i][0] == '-' && argv[i][1] == '-') {
			// a test run: errors while the options are read (a missing ROM) are 125
			fatal_exit_code = EXIT_USAGE;
		}
	}
}

void kit_run_print_help(void)
{
	fputs(help_text, stdout);
}

static uint32_t parse_count(const char *opt, const char *val, uint8_t allow_secs, uint8_t *is_secs)
{
	char *end;
	unsigned long n = strtoul(val, &end, 10);
	if (allow_secs && *end == 's' && !end[1]) {
		*is_secs = 1;
	} else if (*end || end == val) {
		usage_error("bad number for %s", opt);
	}
	return (uint32_t)n;
}

int kit_run_parse(int argc, char **argv, int i)
{
	char name[64];
	const char *arg = argv[i], *val = NULL, *eq = strchr(arg, '=');
	int used = 0;
	if (eq && eq - arg < (int)sizeof(name)) {
		memcpy(name, arg, eq - arg);
		name[eq - arg] = 0;
		val = eq + 1;
	} else {
		snprintf(name, sizeof(name), "%s", arg);
	}
	static const char *with_value[] = {
		"--timeout", "--script", "--out", "--tail", "--snap-stable", "--stable-frames", "--prof-out",
		"--init", "--ctrl", "--sram", "--bench", "--sym", NULL
	};
	static const char *flags[] = {"--headless", "--bench-write", "--odd-check", "--no-stale-check", NULL};
	uint8_t needs_value = 0, known = 0;
	for (int j = 0; with_value[j]; j++) {
		if (!strcmp(name, with_value[j])) {
			needs_value = known = 1;
		}
	}
	for (int j = 0; flags[j]; j++) {
		if (!strcmp(name, flags[j])) {
			known = 1;
		}
	}
	if (!strcmp(name, "--send")) {
		return 2; // handled in kit_run_prescan
	}
	if (!known) {
		usage_error("unknown option %s", arg);
	}
	if (needs_value && !val) {
		if (i + 1 >= argc) {
			usage_error("%s needs a value", name);
		}
		val = argv[i + 1];
		used = 1;
	} else if (!needs_value && val) {
		usage_error("%s takes no value", name);
	}
	active = 1;
	uint8_t secs = 0;
	if (!strcmp(name, "--headless")) {
		kit_headless = 1;
	} else if (!strcmp(name, "--timeout")) {
		uint32_t n = parse_count(name, val, 1, &secs);
		if (!n) {
			usage_error("%s must be at least 1", name);
		}
		if (secs) {
			timeout_secs = n;
		} else {
			timeout_frames = n;
		}
	} else if (!strcmp(name, "--script")) {
		scripts = realloc(scripts, (num_scripts + 1) * sizeof(char *));
		scripts[num_scripts++] = val;
	} else if (!strcmp(name, "--out")) {
		kit_out_dir = strdup(val);
	} else if (!strcmp(name, "--tail")) {
		tail = (int32_t)parse_count(name, val, 0, &secs);
	} else if (!strcmp(name, "--snap-stable")) {
		snap_path = strdup(val);
		kit_display_watch = 1;
	} else if (!strcmp(name, "--stable-frames")) {
		stable_frames = parse_count(name, val, 0, &secs);
		if (!stable_frames) {
			usage_error("%s must be at least 1", name);
		}
	} else if (!strcmp(name, "--prof-out")) {
		prof_out = strdup(val);
	} else if (!strcmp(name, "--init")) {
		init_file = strdup(val);
	} else if (!strcmp(name, "--sym")) {
		sym_path = strdup(val);
	} else if (!strcmp(name, "--ctrl")) {
		ctrl_path = strdup(val);
	} else if (!strcmp(name, "--sram")) {
		sram_set = 1;
		if (!strcmp(val, "none")) {
			sram_mode = 1;
		} else if (!strcmp(val, "keep")) {
			sram_mode = 0;
		} else {
			sram_mode = 2;
			sram_dir = strdup(val);
		}
	} else if (!strcmp(name, "--bench")) {
		bench_path = strdup(val);
	} else if (!strcmp(name, "--bench-write")) {
		bench_write = 1;
	} else if (!strcmp(name, "--odd-check")) {
		odd_check = 1;
	} else if (!strcmp(name, "--no-stale-check")) {
		no_stale_check = 1;
	}
	return used;
}

uint8_t kit_run_sram(const char **dir)
{
	*dir = sram_dir;
	return sram_mode;
}

// ---------------------------------------------------------------------------
// bench: baseline compare (format: README.fork.md)

typedef struct {
	char    *key;
	int64_t *vals;
	uint32_t n, cap;
} bench_key;

static bench_key *bkeys;
static uint32_t num_bkeys, bkeys_cap;

static bench_key *bench_find(const char *key, uint8_t create)
{
	for (uint32_t i = 0; i < num_bkeys; i++) {
		if (!strcmp(bkeys[i].key, key)) {
			return bkeys + i;
		}
	}
	if (!create) {
		return NULL;
	}
	if (num_bkeys == bkeys_cap) {
		bkeys_cap = bkeys_cap ? bkeys_cap * 2 : 32;
		bkeys = realloc(bkeys, bkeys_cap * sizeof(bench_key));
	}
	bench_key *k = bkeys + num_bkeys++;
	memset(k, 0, sizeof(*k));
	k->key = strdup(key);
	return k;
}

static void bench_add(const char *key, int64_t v)
{
	bench_key *k = bench_find(key, 1);
	if (k->n == k->cap) {
		k->cap = k->cap ? k->cap * 2 : 16;
		k->vals = realloc(k->vals, k->cap * sizeof(int64_t));
	}
	k->vals[k->n++] = v;
}

static int is_ident_start(char c) { return isalpha((unsigned char)c) || c == '_'; }
static int is_ident(char c) { return isalnum((unsigned char)c) || c == '_'; }

// every key=value on a BENCH line: [A-Za-z_][A-Za-z0-9_]*=-?[0-9]+, left to right
static void bench_scan(const char *s)
{
	char key[256];
	while (*s)
	{
		if (!is_ident_start(*s)) {
			s++;
			continue;
		}
		const char *p = s;
		while (is_ident(*p)) {
			p++;
		}
		const char *v = p;
		if (*v == '=') {
			v++;
			const char *d = v + (*v == '-');
			if (isdigit((unsigned char)*d)) {
				const char *e = d;
				while (isdigit((unsigned char)*e)) {
					e++;
				}
				size_t len = p - s < (long)sizeof(key) - 1 ? (size_t)(p - s) : sizeof(key) - 1;
				memcpy(key, s, len);
				key[len] = 0;
				bench_add(key, strtoll(v, NULL, 10));
				s = e;
				continue;
			}
		}
		s++;
	}
}

static int cmp_i64(const void *a, const void *b)
{
	int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
	return x < y ? -1 : x > y;
}

static int64_t bench_agg(bench_key *k, const char *rule)
{
	uint32_t n = k->n, start = 0;
	if (!rule || !*rule) {
		if (n < 3) {
			return k->vals[n - 1];
		}
		start = 1; // median without the first (warm-up) value
	} else if (!strcmp(rule, "last")) {
		return k->vals[n - 1];
	} else if (!strcmp(rule, "first")) {
		return k->vals[0];
	} else if (!strcmp(rule, "min") || !strcmp(rule, "max")) {
		int64_t m = k->vals[0];
		for (uint32_t i = 1; i < n; i++) {
			if (rule[1] == 'i' ? k->vals[i] < m : k->vals[i] > m) {
				m = k->vals[i];
			}
		}
		return m;
	}
	uint32_t mc = n - start;
	int64_t *tmp = malloc(mc * sizeof(int64_t));
	memcpy(tmp, k->vals + start, mc * sizeof(int64_t));
	qsort(tmp, mc, sizeof(int64_t), cmp_i64);
	int64_t r = tmp[(mc + 1) / 2 - 1];
	free(tmp);
	return r;
}

typedef struct {
	char *raw, *key, *tol, *agg;
	double expected;
} base_line;

static char *trim_ws(char *s)
{
	while (*s == ' ' || *s == '\t') {
		s++;
	}
	char *e = s + strlen(s);
	while (e > s && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r' || e[-1] == '\n')) {
		*--e = 0;
	}
	return s;
}

static int valid_tol(const char *t)
{
	if (!strcmp(t, "exact")) {
		return 1;
	}
	const char *p = t;
	uint8_t pct = t[strlen(t) - 1] == '%';
	if (!pct && *p == '-') {
		p++;
	}
	if (!isdigit((unsigned char)*p)) {
		return 0;
	}
	while (isdigit((unsigned char)*p)) {
		p++;
	}
	if (*p == '.') {
		p++;
		if (!isdigit((unsigned char)*p)) {
			return 0;
		}
		while (isdigit((unsigned char)*p)) {
			p++;
		}
	}
	return pct ? (*p == '%' && !p[1]) : !*p;
}

// Returns 0, EXIT_BENCH (out of tolerance) or EXIT_SCRIPT (missing/malformed baseline, missing key).
static int bench_run(void)
{
	// prof.<name> rows are added as they come (kit_line_tap); BENCH lines from the KDEBUG hook
	base_line *lines = NULL;
	uint32_t nlines = 0;
	FILE *f = fopen(bench_path, "r");
	if (!f && !bench_write) {
		fprintf(stderr, "blastem: bench baseline not found: %s (--bench-write creates it)\n", bench_path);
		return EXIT_SCRIPT;
	}
	if (f) {
		char buf[4096];
		while (fgets(buf, sizeof(buf), f))
		{
			lines = realloc(lines, (nlines + 1) * sizeof(base_line));
			base_line *l = lines + nlines++;
			memset(l, 0, sizeof(*l));
			char *t = trim_ws(buf);
			l->raw = strdup(t == buf ? buf : buf); // raw line without its line end
			char *nl = l->raw + strlen(l->raw);
			while (nl > l->raw && (nl[-1] == '\n' || nl[-1] == '\r')) {
				*--nl = 0;
			}
			if (!*t || *t == '#') {
				continue;
			}
			char *fld[4] = {0};
			int nf = 0;
			for (char *tok = strtok(t, " \t"); tok; tok = strtok(NULL, " \t")) {
				if (nf < 4) {
					fld[nf] = tok;
				}
				nf++;
			}
			if (nf < 3) {
				fprintf(stderr, "blastem: %s:%u: malformed baseline line (need: key expected tolerance [agg])\n", bench_path, nlines);
				fclose(f);
				return EXIT_SCRIPT;
			}
			for (uint32_t j = 0; j + 1 < nlines; j++) {
				if (lines[j].key && !strcmp(lines[j].key, fld[0])) {
					fprintf(stderr, "blastem: %s:%u: duplicate baseline key '%s'\n", bench_path, nlines, fld[0]);
					fclose(f);
					return EXIT_SCRIPT;
				}
			}
			if (!valid_tol(fld[2])) {
				fprintf(stderr, "blastem: %s:%u: malformed tolerance '%s' (want: exact | N%% | N)\n", bench_path, nlines, fld[2]);
				fclose(f);
				return EXIT_SCRIPT;
			}
			if (nf >= 4 && strcmp(fld[3], "median") && strcmp(fld[3], "last") && strcmp(fld[3], "first")
				&& strcmp(fld[3], "min") && strcmp(fld[3], "max")) {
				fprintf(stderr, "blastem: %s:%u: unknown agg '%s' (want: median|last|first|min|max)\n", bench_path, nlines, fld[3]);
				fclose(f);
				return EXIT_SCRIPT;
			}
			l->key = strdup(fld[0]);
			l->expected = strtod(fld[1], NULL);
			l->tol = strdup(fld[2]);
			l->agg = nf >= 4 ? strdup(fld[3]) : NULL;
		}
		fclose(f);
	}
	if (!num_bkeys) {
		fprintf(stderr, "blastem: warning: no BENCH lines in this run\n");
	}

	if (bench_write) {
		FILE *o = fopen(bench_path, "w");
		if (!o) {
			fprintf(stderr, "blastem: cannot write %s\n", bench_path);
			return EXIT_USAGE;
		}
		uint32_t nkeys = 0;
		if (!lines) {
			fprintf(o, "# key   expected   tolerance   [agg]\n");
			fprintf(o, "# tolerance: exact | N%% | N (absolute)   agg: median|last|first|min|max\n\n");
			for (uint32_t i = 0; i < num_bkeys; i++) {
				char v[32];
				snprintf(v, sizeof(v), "%lld", (long long)bench_agg(bkeys + i, NULL));
				fprintf(o, "%-12s %-12s %s\n", bkeys[i].key, v, "1%");
			}
			fclose(o);
			fprintf(stderr, "blastem: wrote new baseline: %s (%u key(s))\n", bench_path, num_bkeys);
			return 0;
		}
		for (uint32_t i = 0; i < nlines; i++) {
			base_line *l = lines + i;
			if (!l->key) {
				fprintf(o, "%s\n", l->raw);
				continue;
			}
			nkeys++;
			bench_key *k = bench_find(l->key, 0);
			if (k) {
				fprintf(o, "%s\t%lld\t%s%s%s\n", l->key, (long long)bench_agg(k, l->agg), l->tol, l->agg ? "\t" : "", l->agg ? l->agg : "");
			} else {
				fprintf(o, "%s\n", l->raw);
				fprintf(stderr, "blastem: warning: baseline key '%s' not in this run, kept unchanged\n", l->key);
			}
		}
		for (uint32_t i = 0; i < num_bkeys; i++) {
			uint8_t found = 0;
			for (uint32_t j = 0; j < nlines; j++) {
				found |= lines[j].key && !strcmp(lines[j].key, bkeys[i].key);
			}
			if (!found) {
				fprintf(o, "%s\t%lld\t1%%\n", bkeys[i].key, (long long)bench_agg(bkeys + i, NULL));
				nkeys++;
				fprintf(stderr, "blastem: note: new key '%s' added with tolerance 1%%\n", bkeys[i].key);
			}
		}
		fclose(o);
		fprintf(stderr, "blastem: updated baseline: %s (%u key(s))\n", bench_path, nkeys);
		return 0;
	}

	uint32_t missing = 0;
	for (uint32_t i = 0; i < nlines; i++) {
		if (lines[i].key && !bench_find(lines[i].key, 0)) {
			if (!missing++) {
				fprintf(stderr, "blastem: bench keys in %s not found in this run:\n", bench_path);
			}
			fprintf(stderr, "  - %s\n", lines[i].key);
		}
	}
	if (missing) {
		return EXIT_SCRIPT;
	}
	// table: KEY BASELINE CURRENT DELTA VERDICT (stderr; stdout carries the ROM's lines)
	int keyw = 3, expw = 8, curw = 7, deltaw = 5, fail = 0;
	char (*exps)[32] = calloc(nlines, 32), (*curs)[32] = calloc(nlines, 32), (*deltas)[32] = calloc(nlines, 32);
	int8_t *dir = calloc(nlines, 1);
	uint8_t *ok = calloc(nlines, 1);
	for (uint32_t i = 0; i < nlines; i++) {
		base_line *l = lines + i;
		if (!l->key) {
			continue;
		}
		double cur = (double)bench_agg(bench_find(l->key, 0), l->agg);
		double diff = cur - l->expected, absdiff = diff < 0 ? -diff : diff;
		if (!strcmp(l->tol, "exact")) {
			ok[i] = diff == 0;
		} else if (l->tol[strlen(l->tol) - 1] == '%') {
			double e = l->expected < 0 ? -l->expected : l->expected;
			ok[i] = absdiff <= e * strtod(l->tol, NULL) / 100.0;
		} else {
			ok[i] = absdiff <= strtod(l->tol, NULL);
		}
		if (l->expected == 0) {
			snprintf(deltas[i], 32, "%s", diff == 0 ? "0.00%" : "n/a");
		} else {
			snprintf(deltas[i], 32, "%+.2f%%", diff / l->expected * 100.0);
		}
		dir[i] = diff > 0 ? 1 : diff < 0 ? -1 : 0;
		fail |= !ok[i];
		snprintf(exps[i], 32, "%.0f", l->expected);
		snprintf(curs[i], 32, "%.0f", cur);
		int n;
		if ((n = (int)strlen(l->key)) > keyw) keyw = n;
		if ((n = (int)strlen(exps[i])) > expw) expw = n;
		if ((n = (int)strlen(curs[i])) > curw) curw = n;
		if ((n = (int)strlen(deltas[i])) > deltaw) deltaw = n;
	}
	fprintf(stderr, "%-*s  %*s  %*s  %*s  %s\n", keyw, "KEY", expw, "BASELINE", curw, "CURRENT", deltaw, "DELTA", "VERDICT");
	for (uint32_t i = 0; i < nlines; i++) {
		if (lines[i].key) {
			fprintf(stderr, "%-*s  %*s  %*s  %*s  %s\n", keyw, lines[i].key, expw, exps[i], curw, curs[i], deltaw, deltas[i],
				ok[i] ? "OK" : dir[i] > 0 ? "FAIL (REGRESSION)" : "FAIL (IMPROVED)");
		}
	}
	for (uint32_t i = 0; i < nlines; i++) {
		if (lines[i].key && !ok[i]) {
			fprintf(stderr, "FAIL %s: current %s is %s than baseline %s (tolerance %s) -- %s\n", lines[i].key, curs[i],
				dir[i] > 0 ? "worse" : "better", exps[i], lines[i].tol, dir[i] > 0 ? "REGRESSION" : "IMPROVED");
			if (dir[i] < 0) {
				fprintf(stderr, "     an out-of-tolerance improvement usually means the baseline is stale: refresh it with --bench-write\n");
			}
		}
	}
	return fail ? EXIT_BENCH : 0;
}

// ---------------------------------------------------------------------------
// ending the run

// --odd-check: a run with odd accesses ends with EXIT_ODD, whatever it would have returned
static int odd_code(int code)
{
	uint32_t pcs = kit_odd_finish();
	if (!pcs || code == EXIT_USAGE) {
		return code;
	}
	fprintf(stderr, "blastem: odd addresses accessed at %u PC(s) (exit %d instead of %d)\n", pcs, EXIT_ODD, code);
	return EXIT_ODD;
}

static void finish(int code, const char *why)
{
	if (code == 0 && bench_path) {
		code = bench_run();
	}
	code = odd_code(code);
	if (why) {
		fprintf(stderr, "blastem: %s (exit %d)\n", why, code);
	}
	fflush(stdout);
	fflush(stderr);
	if (kit_line_file) {
		fclose(kit_line_file);
		kit_line_file = NULL;
	}
	render_exit(code);
}

static void request_exit(int code, uint32_t frame)
{
	// the first request wins; a script failure overrides a pending pass
	if (pending_code < 0 || (code >= EXIT_SCRIPT && pending_code < EXIT_SCRIPT)) {
		pending_code = code;
		pending_frame = frame;
	}
}

static void frame_hook(uint32_t finished)
{
	if (pending_code >= 0 && finished >= pending_frame) {
		finish(pending_code, pending_code == EXIT_SCRIPT ? "script failed" : NULL);
	}
	if (snap_done) {
		finish(0, NULL);
	}
	uint32_t last;
	if (kit_headless && num_scripts && kit_script_finished(&last) && finished >= last + (uint32_t)tail) {
		finish(0, NULL);
	}
	if (timeout_frames && finished + 1 >= timeout_frames) {
		char why[64];
		snprintf(why, sizeof(why), "timeout after %u frames", timeout_frames);
		finish(EXIT_TIMEOUT, why);
	}
}

void kit_run_paused(void)
{
	if (kit_headless && !ctrl_path) {
		finish(pending_code >= 0 ? pending_code : 0, pending_code == EXIT_SCRIPT ? "script failed" : NULL);
	}
}

void kit_run_debugger_eof(void)
{
	if (kit_headless || headless) {
		fflush(stdout);
		fputs("\nThe debugger was entered, but there are no more commands on standard input: giving up\n", stderr);
		exit(EXIT_FREEZE);
	}
}

static void kdebug_hook(const char *msg, uint32_t frame)
{
	if (bench_path && strstr(msg, "BENCH")) {
		bench_scan(msg);
	}
	if (strncmp(msg, "ROMTEST_EXIT ", 13)) {
		return;
	}
	const char *p = msg + 13;
	char *end;
	long n = strtol(p, &end, 10);
	while (*end == '\n' || *end == '\r' || *end == ' ') {
		end++;
	}
	if (end == p || *end || n < 0 || n > 99) {
		return;
	}
	// in a window the line is only logged, so the result screen stays readable
	if (kit_headless) {
		request_exit((int)n, frame);
	}
}

static void line_tap(const char *line)
{
	if (!strncmp(line, "KIT SCRIPT error", 16) || !strncmp(line, "KIT SCRIPT warn", 15) || !strncmp(line, "KIT INIT error", 14)) {
		request_exit(EXIT_SCRIPT, 0);
	} else if (bench_path && !strncmp(line, "KIT PROF ", 9)) {
		// " <name>=<cycles>:<hits>": prof.<name> from rows with hits >= 1
		char key[256] = "prof.";
		for (const char *p = line + 9; (p = strchr(p, ' ')); ) {
			p++;
			const char *eq = strchr(p, '='), *colon = eq ? strchr(eq, ':') : NULL, *sp = strchr(p, ' ');
			if (!eq || !colon || (sp && colon > sp)) {
				continue;
			}
			unsigned long hits = strtoul(colon + 1, NULL, 10);
			size_t len = eq - p < (long)sizeof(key) - 6 ? (size_t)(eq - p) : sizeof(key) - 6;
			if (hits) {
				memcpy(key + 5, p, len);
				key[5 + len] = 0;
				bench_add(key, strtoll(eq + 1, NULL, 10));
			}
		}
	}
}

void kit_run_capture_failed(const char *path)
{
	if (active) {
		request_exit(EXIT_SCRIPT, 0);
	}
}

static uint64_t frame_hash(pixel_t *buffer, int width, int height, int pitch)
{
	uint64_t h = 1469598103934665603ull;
	for (int y = 0; y < height; y++) {
		const uint8_t *row = (const uint8_t *)buffer + (size_t)y * pitch;
		for (size_t x = 0; x < (size_t)width * sizeof(pixel_t); x++) {
			h = (h ^ row[x]) * 1099511628211ull;
		}
	}
	return h ^ ((uint64_t)width << 48) ^ ((uint64_t)height << 32);
}

static uint8_t one_colour(pixel_t *buffer, int width, int height, int pitch)
{
	pixel_t c = buffer[0];
	for (int y = 0; y < height; y++) {
		const pixel_t *row = (const pixel_t *)((const uint8_t *)buffer + (size_t)y * pitch);
		for (int x = 0; x < width; x++) {
			if (row[x] != c) {
				return 0;
			}
		}
	}
	return 1;
}

void kit_run_frame_pixels(pixel_t *buffer, int width, int height, int pitch)
{
	static uint64_t last;
	static uint32_t same;
	if (!snap_path || snap_done) {
		return;
	}
	// headless frames arrive on the emulation thread right after the frame's last line
	uint8_t display = kit_display_seen;
	kit_display_seen = 0;
	if (!display || one_colour(buffer, width, height, pitch)) {
		same = 0;
		return;
	}
	uint64_t h = frame_hash(buffer, width, height, pitch);
	same = (same && h == last) ? same + 1 : 1;
	last = h;
	if (same < stable_frames) {
		return;
	}
	char *path = kit_out_path(snap_path);
	FILE *f = fopen(path, "wb");
	if (!f) {
		fprintf(stderr, "blastem: cannot write %s\n", path);
		request_exit(EXIT_SCRIPT, 0);
	} else {
		save_png(f, buffer, width, height, pitch);
		fclose(f);
		snap_done = 1;
	}
	free(path);
}

static int wall_timeout(void *data)
{
	render_sleep_ms(timeout_secs * 1000);
	int code = odd_code(EXIT_TIMEOUT);
	fprintf(stderr, "blastem: timeout after %u s (exit %d)\n", timeout_secs, code);
	fflush(stdout);
	fflush(stderr);
	_Exit(code);
	return 0;
}

// ---------------------------------------------------------------------------
// stale-ROM warning: a project file newer than the ROM

static time_t newest_time;
static char *newest_path;

static void scan_tree(const char *dir, const char *rel, int depth)
{
	DIR *d = opendir(dir);
	if (!d) {
		return;
	}
	struct dirent *e;
	while ((e = readdir(d)))
	{
		if (e->d_name[0] == '.') {
			continue;
		}
		char *full = path_append(dir, e->d_name);
		char *r = alloc_concat_m(3, (char const *[]){rel, "/", e->d_name});
		struct stat st;
		if (!stat(full, &st)) {
			if (S_ISDIR(st.st_mode)) {
				if (depth < 8) {
					scan_tree(full, r, depth + 1);
				}
			} else if (st.st_mtime > newest_time) {
				newest_time = st.st_mtime;
				free(newest_path);
				newest_path = strdup(r);
				r = NULL;
			}
		}
		free(r);
		free(full);
	}
	closedir(d);
}

static void stale_check(const char *rom)
{
	struct stat st;
	if (stat(rom, &st)) {
		return;
	}
	time_t rom_time = st.st_mtime;
	char *dir;
	if (is_absolute_path((char *)rom)) {
		dir = path_dirname(rom);
	} else {
		char cwd[4096];
		if (!getcwd(cwd, sizeof(cwd))) {
			return;
		}
		char *abs = path_append(cwd, rom);
		dir = path_dirname(abs);
		free(abs);
	}
	for (int level = 0; dir && level < 3; level++)
	{
		char *mk = path_append(dir, "Makefile"), *src = path_append(dir, "src");
		uint8_t is_root = !stat(mk, &st) || (!stat(src, &st) && S_ISDIR(st.st_mode));
		free(mk);
		free(src);
		if (is_root) {
			newest_time = rom_time;
			static const char *subdirs[] = {"src", "inc", "res"};
			for (int i = 0; i < 3; i++) {
				char *sub = path_append(dir, subdirs[i]);
				scan_tree(sub, subdirs[i], 0);
				free(sub);
			}
			mk = path_append(dir, "Makefile");
			if (!stat(mk, &st) && st.st_mtime > newest_time) {
				newest_time = st.st_mtime;
				free(newest_path);
				newest_path = strdup("Makefile");
			}
			free(mk);
			if (newest_path) {
				fprintf(stderr, "blastem: warning: %s is older than %s (by %ld s); rebuild?\n",
					rom, newest_path, (long)(newest_time - rom_time));
			}
			break;
		}
		char *parent = path_append(dir, "..");
		if (!strcmp(parent, dir)) {
			free(parent);
			break;
		}
		free(dir);
		dir = parent;
	}
	free(dir);
}

// ---------------------------------------------------------------------------

static void cmd_hook(const char *line)
{
	ctrl_fifo_command(line);
}

void kit_run_setup(const char *rom, uint8_t b_mode)
{
	// script verbs (expect, exit, anchor) work in any run
	kit_script_cmd_hook = cmd_hook;
	kit_script_exit_hook = request_exit;
	kit_frame_hook = frame_hook;
	kit_kdebug_hook = kdebug_hook;
	if (rom && !no_stale_check && (active || (!b_mode && !getenv("BLASTEM_CTRL_SOCK") && !getenv("BLASTEM_CTRL_INIT")))) {
		stale_check(rom);
	}
	if (!active) {
		return;
	}
	if (kit_headless && b_mode) {
		usage_error("%s cannot be combined with -b", "--headless");
	}
	if (kit_headless && !rom) {
		usage_error("%s needs a ROM file", "--headless");
	}
	if (bench_write && !bench_path) {
		usage_error("%s needs --bench FILE", "--bench-write");
	}
	fatal_exit_code = EXIT_USAGE;
	kit_line_tap = line_tap;
	if (kit_out_dir && !ensure_dir_exists(kit_out_dir)) {
		usage_error("cannot create --out directory %s", kit_out_dir);
	}
	if (prof_out) {
		char *path = kit_out_path(prof_out);
		kit_line_file = fopen(path, "w");
		if (!kit_line_file) {
			usage_error("cannot write --prof-out file %s", path);
		}
		free(path);
	}
	ctrl_fifo_set_paths(ctrl_path, init_file, kit_headless);
	if (kit_headless) {
		force_no_terminal();
		freeze_exit_code = EXIT_FREEZE;
		char *choice = getenv("BLASTEM_FREEZE_ACTION");
		if (!choice || !strcmp(choice, "ask")) {
			config = tern_insert_path(config, "ui\0machine_freeze_action\0", (tern_val){.ptrval = strdup("fatal")}, TVAL_PTR);
		}
		if (!sram_set) {
			sram_mode = 1;
		}
		if (!timeout_frames && !timeout_secs) {
			timeout_frames = 18000;
		}
		render_set_headless();
	}
	// after force_no_terminal(): the KIT SYM line must not open a console on Windows (stdout would leave the pipe)
	if (sym_path && kit_sym_load(sym_path)) {
		usage_error("cannot read symbols from %s", sym_path);
	}
	if (timeout_secs) {
		render_thread thread;
		render_create_thread(&thread, "kit_timeout", wall_timeout, NULL);
	}
}

void kit_run_start(void)
{
	if (odd_check) {
		kit_prof_bind_system();
		if (kit_odd_arm()) {
			usage_error("%s cannot be used here", "--odd-check");
		}
	}
	if (!num_scripts) {
		return;
	}
	kit_script_set_capture(render_save_screenshot, render_save_screenshot_burst);
	if (!kit_script_load_files(scripts, num_scripts)) {
		// shots of this run only: an old PNG never passes for a new one
		kit_script_delete_outputs();
	}
}
