// SPDX-License-Identifier: GPL-2.0-only
/* startup.c against a scripted card layer.
 *
 * Built and run by tools/test.sh.
 *
 * gc573_card_load/unload/status/engine are replaced here: each load is
 * identified as a load mode from its options, checked against the script
 * and answered with the scripted status text. This tests the startup
 * decisions and the checkpoint; it says nothing about what the hardware
 * reports for those loads.
 */
#include <assert.h>
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include <sys/stat.h>
#include "startup_internal.h"

/* ---- Log ----------------------------------------------------------------- */

static char log_text[1 << 18];

void gc573_log(int priority, const char *format, ...)
{
	char line[1024];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	if (strlen(log_text) + strlen(line) + 2 < sizeof(log_text)) {
		strcat(log_text, line);
		strcat(log_text, "\n");
	}
	if (priority <= LOG_NOTICE)
		fprintf(stderr, "  log<%d> %s\n", priority, line);
}

static bool logged(const char *needle)
{
	return strstr(log_text, needle);
}

/* ---- Scripted card layer ----------------------------------------------- */

struct gc573_card {
	struct gc573_options options;
	char *text;
	bool engine;
};

struct load {
	const char *mode;
	const char *text;
	unsigned int phase;	/* checked when nonzero */
	int error;
};

static const char *const all_modes[] = {
	"capture-profile", "scaled-video", "scaled-video-144hz", "capture-wait-scaled",
	"capture-wait-144hz", "passthrough-video", "sink-edid", "capture-video",
	"capture-wait", "capture-once", "fpga-status", "receiver-output",
	"receiver-video", "splitter-port2-output", "splitter-port2-activate",
	"splitter-port1-output", "splitter-port1-setup", "splitter-port1-clock",
	"splitter-port1-activate", "splitter-edid-enable", "splitter-edid-read",
	"splitter-input", "splitter-link-status", "splitter-tx-finish",
	"splitter-tx-initialize", "splitter-tx-ports", "splitter-tx-prepare",
	"splitter-rx-finish", "splitter-rx-setup", "splitter-rx-calibrate",
	"splitter-map", "splitter-timing", "splitter-clock", "splitter-prepare",
	"splitter-startup", "splitter-id", "receiver-input", "receiver-edid-configure",
	"receiver-edid-read", "receiver-timing", "receiver-clock", "receiver-calibrate",
	"receiver-init", "receiver-write-test", "receiver-status", "receiver-id",
	"identity", "i2c-id", "i2c-layout", "block-id", "board-state", "gpio-prepare",
};
#define MODE_COUNT (sizeof(all_modes) / sizeof(all_modes[0]))

static const struct load *script;
static unsigned int script_count, script_next;
static const char *calls[64];
static unsigned int call_phases[64], call_count;
static unsigned int live_cards, unloads, engine_unloads, before_unloads;
static unsigned int sleeps;
static struct gc573_startup *current_startup;

static bool options_equal(const struct gc573_options *a, const struct gc573_options *b)
{
#define SAME(name) if (a->name != b->name) return false;
	GC573_ACTIONS(SAME)
	SAME(experimental_144hz) SAME(scaled_capture) SAME(passthrough_only)
	SAME(hdmi_start_phase) SAME(splitter_tx_port) SAME(read_count)
#undef SAME
	return !memcmp(a->read_offsets, b->read_offsets, a->read_count * sizeof(a->read_offsets[0]));
}

static const char *identify(const struct gc573_options *o)
{
	struct gc573_options candidate;
	const char *found = NULL;
	unsigned int i;

	for (i = 0; i < MODE_COUNT; i++) {
		/* A deferred load always carries its handoff phase. */
		if (!strncmp(all_modes[i], "capture-wait", 12) && !o->hdmi_start_phase)
			continue;
		assert(!gc573_startup_options(all_modes[i], o->hdmi_start_phase, &candidate));
		if (options_equal(o, &candidate)) {
			assert(!found);
			found = all_modes[i];
		}
	}
	assert(found);
	return found;
}

int gc573_card_load(struct gc573_hw *hw, const struct gc573_options *options,
		    struct gc573_card **out)
{
	const char *mode = identify(options);
	const struct load *entry;
	struct gc573_card *card;

	(void)hw;
	/* Loads never overlap: the previous capture device is gone. */
	assert(!current_startup || !gc573_startup_card(current_startup));
	assert(call_count < 64);
	calls[call_count] = mode;
	call_phases[call_count++] = options->hdmi_start_phase;
	if (script_next >= script_count) {
		fprintf(stderr, "unscripted load %s\n", mode);
		abort();
	}
	entry = &script[script_next++];
	if (strcmp(entry->mode, mode)) {
		fprintf(stderr, "expected load %s, got %s\n", entry->mode, mode);
		abort();
	}
	assert(!entry->phase || entry->phase == options->hdmi_start_phase);
	if (entry->error)
		return entry->error;
	card = calloc(1, sizeof(*card));
	assert(card);
	card->options = *options;
	card->text = strdup(entry->text ? entry->text : "");
	card->engine = options->capture_video;
	live_cards++;
	*out = card;
	return 0;
}

void gc573_card_unload(struct gc573_card *card)
{
	assert(card && live_cards);
	unloads++;
	engine_unloads += card->engine;
	live_cards--;
	free(card->text);
	free(card);
}

struct gc573_engine *gc573_card_engine(struct gc573_card *card)
{
	return card->engine ? (struct gc573_engine *)card : NULL;
}

void gc573_card_status(struct gc573_card *card, FILE *out)
{
	fputs(card->text, out);
}

static void before_unload(void *ctx)
{
	struct gc573_startup *s = *(struct gc573_startup **)ctx;

	/* Called while the engine still exists. */
	assert(s && gc573_startup_card(s) && gc573_card_engine(gc573_startup_card(s)));
	before_unloads++;
}

static void test_sleep(unsigned int milliseconds)
{
	assert(milliseconds == 1000);
	sleeps++;
}

/* ---- Fixtures ------------------------------------------------------------ */

#define READY "capture_video_registered=1\ncapture_error=0\nled_error=0\nled_rgb_complete=1\n" \
	"led_live_divider=0x000003af\nled_live_enabled=0x0000001f\n"
#define INPUT "bar0[0x00001004]=0x00000001\nbar0[0x00001008]=0x00000780\nbar0[0x0000100c]=0x00000438\n"
/* Every value the checked chip phases expect, as a successful step reports it. */
#define PASS "block_error=0\nreceiver_setup_complete=1\ninit_error=0\ninit_table_complete=1\n" \
	"cal_error=0\ncal_completion_seen=1\ncal_cleanup_complete=1\nsplitter_error=0\n" \
	"splitter_start_complete=1\nsplitter_prepare_error=0\nsplitter_prepare_complete=1\n" \
	"splitter_ports_error=0\nsplitter_ports_tail_complete=1\nsplitter_link_error=0\n" \
	"splitter_link_complete=1\nsignal_error=0\n"
#define BOARD(gpio) "bar0[0x00000000]=0x20201015\nbar0[0x00000040]=" gpio "\n"
#define COLD_PREFIX \
	{ "receiver-id", PASS, 0, 0 }, { "receiver-init", PASS, 0, 0 }, \
	{ "receiver-calibrate", PASS, 0, 0 }, { "splitter-startup", PASS, 0, 0 }, \
	{ "splitter-prepare", PASS, 0, 0 }, { "splitter-tx-finish", PASS, 0, 0 }

static char state_root[PATH_MAX];
static unsigned int state_count;
static const char *hw_name = "0000:05:00.0";

static const char *test_hw_name(struct gc573_hw *hw)
{
	(void)hw;
	return hw_name;
}
static const struct gc573_hw_ops test_ops = { .name = test_hw_name };
static struct gc573_hw test_hw = { .ops = &test_ops };

static void write_file(const char *path, const char *text)
{
	FILE *out = fopen(path, "w");

	assert(out);
	fputs(text, out);
	assert(!fclose(out));
}

static void set_boot(const char *boot)
{
	static char path[PATH_MAX + 16];

	snprintf(path, sizeof(path), "%s/boot_id", state_root);
	write_file(path, boot);
	gc573_startup_boot_id_path = path;
}

static void run_script(const struct load *loads, unsigned int count)
{
	script = loads;
	script_count = count;
	script_next = 0;
	call_count = 0;
}

static void script_done(void)
{
	assert(script_next == script_count);
}

static void reset_counts(void)
{
	call_count = unloads = engine_unloads = before_unloads = sleeps = 0;
	log_text[0] = 0;
}

/* A startup over a fresh state directory, prepared for checkpoint calls. */
static struct gc573_startup *new_startup(void)
{
	static struct gc573_startup *handle;
	char dir[PATH_MAX + 32];
	struct gc573_startup *s;

	snprintf(dir, sizeof(dir), "%s/state%u", state_root, state_count++);
	set_boot("test-boot\n");
	hw_name = "0000:05:00.0";
	s = gc573_startup_create(&test_hw, dir, before_unload, &handle);
	assert(s);
	handle = s;
	current_startup = s;
	assert(!gc573_startup_prepare(s));
	reset_counts();
	return s;
}

static void free_startup(struct gc573_startup *s)
{
	gc573_startup_destroy(s);
	current_startup = NULL;
	assert(!live_cards);
}

/* Leave a capture device loaded whose status text is TEXT. */
static void preload(struct gc573_startup *s, const char *text)
{
	static const struct load loads[] = {
		{ "fpga-status", INPUT, 0, 0 }, { "capture-video", READY, 0, 0 },
	};
	struct gc573_card *card;

	run_script(loads, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
	script_done();
	card = gc573_startup_card(s);
	assert(card);
	free(card->text);
	card->text = strdup(text);
	reset_counts();
}

static void expect_calls(const char *const *modes, unsigned int count)
{
	unsigned int i;

	assert(call_count == count);
	for (i = 0; i < count; i++)
		assert(!strcmp(calls[i], modes[i]));
}

static struct gc573_checkpoint checkpoint(struct gc573_startup *s)
{
	struct gc573_checkpoint c;

	assert(gc573_startup_read_checkpoint(s, &c) == 1);
	return c;
}

static bool has_checkpoint(struct gc573_startup *s)
{
	struct gc573_checkpoint c;

	return gc573_startup_read_checkpoint(s, &c) == 1;
}

static struct gc573_fields parse(const char *text)
{
	struct gc573_fields f;

	assert(!gc573_fields_parse(text, strlen(text), &f));
	return f;
}

/* ---- Pure functions ---------------------------------------------------- */

static void test_fields(void)
{
	struct gc573_fields f = parse("a=1\nb=x=y\nnoeq\n=empty\nc=\r\nd=2\re=3\vf=4\x1cg=5\na=3");
	long long n;

	assert(!strcmp(gc573_fields_get(&f, "a"), "3"));
	assert(!strcmp(gc573_fields_get(&f, "b"), "x=y"));
	assert(!strcmp(gc573_fields_get(&f, ""), "empty"));
	assert(!strcmp(gc573_fields_get(&f, "c"), ""));
	assert(!strcmp(gc573_fields_get(&f, "d"), "2"));
	assert(!strcmp(gc573_fields_get(&f, "e"), "3"));
	assert(!strcmp(gc573_fields_get(&f, "f"), "4"));
	assert(!strcmp(gc573_fields_get(&f, "g"), "5"));
	assert(!gc573_fields_get(&f, "noeq"));
	assert(gc573_fields_number(&f, "a") == 3 && gc573_fields_number(&f, "missing") == 0);
	gc573_fields_free(&f);
	f = parse("");
	assert(!f.count);
	gc573_fields_free(&f);

	/* int(value, 0) */
	static const struct { const char *text; bool valid; long long value; } cases[] = {
		{ "0x1f", true, 31 }, { "0X_1F", true, 31 }, { "-67", true, -67 },
		{ "+5", true, 5 }, { " 12\n", true, 12 }, { "0", true, 0 }, { "00", true, 0 },
		{ "0_0", true, 0 }, { "1_000", true, 1000 }, { "0b101", true, 5 },
		{ "0o17", true, 15 }, { "0xffffffff", true, 0xffffffffLL },
		{ "0x000003af", true, 0x3af }, { "-0x10", true, -16 },
		{ "010", false, 0 }, { "1__0", false, 0 }, { "_1", false, 0 }, { "1_", false, 0 },
		{ "0x", false, 0 }, { "0x_", false, 0 }, { "0x__1", false, 0 }, { "abc", false, 0 },
		{ "", false, 0 }, { " ", false, 0 }, { "1 2", false, 0 }, { "0b2", false, 0 },
		{ "+-1", false, 0 }, { "12abc", false, 0 },
		{ "99999999999999999999", false, 0 },
	};
	unsigned int i;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		n = 12345;
		assert(gc573_python_int(cases[i].text, &n) == cases[i].valid);
		if (cases[i].valid)
			assert(n == cases[i].value);
	}
	f = parse("x=010\ny=0x10");
	assert(gc573_fields_number(&f, "x") == 0 && gc573_fields_number(&f, "y") == 16);
	gc573_fields_free(&f);
	printf("fields ok\n");
}

static bool reload(enum gc573_mode mode, const char *text)
{
	struct gc573_fields f = parse(text);
	bool result = gc573_startup_reload_needed(mode, &f);

	gc573_fields_free(&f);
	return result;
}

static void test_decisions(void)
{
	struct gc573_fields f;

	/* tests/startup_test.py test_reload_needed_matches_the_preserve_checks */
	assert(!reload(GC573_MODE_CAPTURE, ""));
	assert(!reload(GC573_MODE_CAPTURE, READY "hdmi_ready=1\n"));
	/* Scaled mode reloads once the first HDMI setup is ready, not before. */
	assert(reload(GC573_MODE_SCALED, READY "hdmi_ready=1\n"));
	assert(!reload(GC573_MODE_SCALED, READY "hdmi_ready=0\n"));
	assert(!reload(GC573_MODE_SCALED, READY "hdmi_ready=1\nscaled_capture=1\n"));
	assert(reload(GC573_MODE_CAPTURE, READY "hdmi_ready=1\nscaled_capture=1\n"));
	assert(reload(GC573_MODE_PASSTHROUGH, READY "hdmi_ready=1\n"));
	assert(!reload(GC573_MODE_PASSTHROUGH, READY "hdmi_ready=1\npassthrough_only=1\n"));
	/* A capture device that is not ready gets checked startup steps, which reload. */
	assert(reload(GC573_MODE_CAPTURE, READY "hdmi_ready=1\nled_error=1\n"));

	/* ready() */
	f = parse(READY);
	assert(gc573_startup_ready(&f));
	gc573_fields_free(&f);
	f = parse(READY "capture_error=-67\n");
	assert(gc573_startup_ready(&f));
	gc573_fields_free(&f);
	f = parse(READY "capture_error=-110\n");
	assert(!gc573_startup_ready(&f));
	gc573_fields_free(&f);
	f = parse(READY "led_live_divider=0x0003ffff\n");
	assert(!gc573_startup_ready(&f));
	gc573_fields_free(&f);

	/* input_ready() */
	f = parse(INPUT);
	assert(gc573_startup_input_ready(&f));
	gc573_fields_free(&f);
	f = parse("bar0[0x00001004]=0x3\nbar0[0x00001008]=1280\nbar0[0x0000100c]=0x2d0\n");
	assert(gc573_startup_input_ready(&f));
	gc573_fields_free(&f);
	f = parse(INPUT "bar0[0x00001004]=0x00000002\n");
	assert(!gc573_startup_input_ready(&f));
	gc573_fields_free(&f);
	f = parse("bar0[0x00001004]=1\nbar0[0x00001008]=2560\nbar0[0x0000100c]=1440\n");
	assert(!gc573_startup_input_ready(&f));
	gc573_fields_free(&f);
	f = parse("");
	assert(!gc573_startup_input_ready(&f));
	gc573_fields_free(&f);

	/* safe_link_race() */
	f = parse("splitter_video_error=-67\nsplitter_video_writes_started=0\n"
		  "receiver_video_error=-67\nreceiver_video_writes_started=0\n");
	assert(gc573_startup_safe_link_race("--splitter-port1-output", &f));
	assert(gc573_startup_safe_link_race("--receiver-output", &f));
	assert(!gc573_startup_safe_link_race("--splitter-port1-activate", &f));
	gc573_fields_free(&f);
	f = parse("splitter_video_error=-67\nsplitter_video_writes_started=1\n");
	assert(!gc573_startup_safe_link_race("--splitter-port1-output", &f));
	gc573_fields_free(&f);
	f = parse("receiver_video_error=-110\nreceiver_video_writes_started=0\n");
	assert(!gc573_startup_safe_link_race("--receiver-output", &f));
	gc573_fields_free(&f);
	printf("decisions ok\n");
}

static void test_modes(void)
{
	static const unsigned int fpga[] = {
		0, 0x10, 0x1c, 0x300, 0x304, 0x1000, 0x1004, 0x1008, 0x100c, 0x1010, 0x1040,
		0x107c, 0x1088,
	};
	static const unsigned int board[] = { 0, 0x10, 0x1c, 0x40, 0x64, 0x180, 0x1a4 };
	struct gc573_options o;
	enum gc573_mode mode;
	unsigned int i;

	for (i = GC573_MODE_CAPTURE; i <= GC573_MODE_EXPERIMENTAL_144HZ; i++) {
		assert(!gc573_mode_parse(gc573_mode_name(i), &mode) && mode == i);
	}
	assert(!strcmp(gc573_mode_name(GC573_MODE_EXPERIMENTAL_144HZ), "experimental-144hz"));
	assert(gc573_mode_parse("Capture", &mode) == -EINVAL);
	assert(gc573_mode_parse("passthrough ", &mode) == -EINVAL);
	assert(gc573_mode_parse(NULL, &mode) == -EINVAL);
	assert(!strcmp(gc573_mode_name(99), "unknown"));

	/* load-probe.sh parameters */
	assert(!gc573_startup_options("fpga-status", 0, &o));
	assert(o.read_count == 13 && !memcmp(o.read_offsets, fpga, sizeof(fpga)));
	assert(!gc573_startup_options("board-state", 0, &o));
	assert(o.read_count == 7 && !memcmp(o.read_offsets, board, sizeof(board)));
	assert(!gc573_startup_options("identity", 0, &o));
	assert(o.read_count == 1 && !o.read_offsets[0] && o.splitter_tx_port == 1);
	assert(!gc573_startup_options("splitter-port2-output", 0, &o));
	assert(o.output_splitter_video && o.splitter_tx_port == 2 && o.read_count == 1);
	assert(!gc573_startup_options("splitter-port2-activate", 0, &o));
	assert(o.activate_splitter_port1 && o.splitter_tx_port == 2);
	assert(!gc573_startup_options("capture-wait-144hz", 6, &o));
	assert(o.capture_video && o.scaled_capture && o.experimental_144hz &&
	       o.hdmi_start_phase == 6 && !o.passthrough_only);
	assert(!gc573_startup_options("capture-wait", 9, &o));
	assert(o.capture_video && o.hdmi_start_phase == 9 && !o.scaled_capture);
	assert(!gc573_startup_options("passthrough-video", 9, &o));
	assert(o.capture_video && o.passthrough_only && !o.hdmi_start_phase);
	assert(!gc573_startup_options("scaled-video", 9, &o));
	assert(o.scaled_capture && !o.hdmi_start_phase && !o.experimental_144hz);
	assert(!gc573_startup_options("receiver-id", 0, &o));
	assert(o.probe_receiver && o.read_count == 1);
	assert(gc573_startup_options("start", 0, &o) == -EINVAL);
	assert(gc573_startup_options("--identity", 0, &o) == -EINVAL);
	printf("modes ok\n");
}

/* ---- Checkpoint ---------------------------------------------------------- */

static void checkpoint_text(struct gc573_startup *s, const char *text)
{
	char path[PATH_MAX + 64];

	snprintf(path, sizeof(path), "%s/state%u/startup-0000:05:00.0.json", state_root,
		 state_count - 1);
	(void)s;
	write_file(path, text);
}

static void expect_invalid_checkpoint(struct gc573_startup *s, const char *text)
{
	struct gc573_checkpoint c;
	const char *message;

	checkpoint_text(s, text);
	assert(gc573_startup_read_checkpoint(s, &c) == -1);
	assert(gc573_startup_failure(s, &message) == GC573_FAILED_ERROR);
	assert(!strcmp(message, "Invalid or stale startup checkpoint; refusing to replay hardware writes"));
}

static void test_checkpoint(void)
{
	struct gc573_startup *s = new_startup();
	char path[PATH_MAX + 64], text[256];
	struct gc573_checkpoint c;
	struct stat st;
	FILE *in;

	assert(!has_checkpoint(s));
	assert(!gc573_startup_save_checkpoint(s, 3, false));
	snprintf(path, sizeof(path), "%s/state%u/startup-0000:05:00.0.json", state_root,
		 state_count - 1);
	assert(!stat(path, &st) && (st.st_mode & 0777) == 0600);
	in = fopen(path, "r");
	assert(in && fgets(text, sizeof(text), in));
	fclose(in);
	assert(!strcmp(text, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", "
		     "\"next\": 3, \"pending\": false}"));
	snprintf(path, sizeof(path), "%s/state%u/startup-0000:05:00.0.tmp", state_root,
		 state_count - 1);
	assert(access(path, F_OK));
	c = checkpoint(s);
	assert(c.next == 3 && !c.pending);
	assert(!gc573_startup_save_checkpoint(s, 18, true));
	c = checkpoint(s);
	assert(c.next == 18 && c.pending);

	/* Python's == accepts true and 1.0 for the version; JSON keeps the last duplicate. */
	checkpoint_text(s, " {\"version\": true, \"boot\": \"test\\u002dboot\", \"bdf\": \"0000:05:00.0\","
			"\"next\": 99, \"pending\": true, \"next\": 4, \"extra\": [1, {\"a\": null}]}\n");
	c = checkpoint(s);
	assert(c.next == 4 && c.pending);
	checkpoint_text(s, "{\"version\": 1.0, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\","
			"\"next\": 0, \"pending\": false}");
	assert(checkpoint(s).next == 0);

	expect_invalid_checkpoint(s, "not json");
	expect_invalid_checkpoint(s, "");
	expect_invalid_checkpoint(s, "[]");
	expect_invalid_checkpoint(s, "{\"version\": 2, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 3, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": \"1\", \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 3, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": true, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 3.0, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": -1, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 19, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 3, \"pending\": 1}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"next\": 3, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": 5, \"bdf\": \"0000:05:00.0\", \"next\": 3, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 3, \"pending\": false} x");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:05:00.0\", \"next\": 03, \"pending\": false}");

	/* tests/startup_test.py test_checkpoint_cannot_cross_boots_or_cards, except
	 * that the state directory now outlives a boot: an earlier boot's
	 * checkpoint is removed and treated as absent, even if otherwise invalid.
	 */
	assert(!gc573_startup_save_checkpoint(s, 3, false));
	hw_name = "0000:06:00.0";
	assert(!gc573_startup_prepare(s));
	hw_name = "0000:05:00.0";
	assert(!gc573_startup_prepare(s));
	snprintf(path, sizeof(path), "%s/state%u/startup-0000:05:00.0.json", state_root,
		 state_count - 1);
	/* The other card's checkpoint file is a different file. */
	assert(checkpoint(s).next == 3);
	checkpoint_text(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:06:00.0\", \"next\": 3, \"pending\": false}");
	expect_invalid_checkpoint(s, "{\"version\": 1, \"boot\": \"test-boot\", \"bdf\": \"0000:06:00.0\", \"next\": 3, \"pending\": false}");
	assert(!gc573_startup_save_checkpoint(s, 3, true));
	set_boot("different-boot\n");
	assert(!gc573_startup_prepare(s));
	assert(gc573_startup_read_checkpoint(s, &c) == 0);
	assert(access(path, F_OK) && logged("earlier boot"));
	checkpoint_text(s, "{\"version\": 7, \"boot\": \"test-boot\"}");
	assert(gc573_startup_read_checkpoint(s, &c) == 0);
	assert(access(path, F_OK));
	assert(!gc573_startup_clear_checkpoint(s));

	/* The address names the checkpoint file; refuse one that is not a BDF. */
	hw_name = "../../etc";
	assert(gc573_startup_prepare(s) == -1);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EINVAL);
	assert(logged("GC573 startup stopped: Invalid PCI address"));
	free_startup(s);
	printf("checkpoint ok\n");
}

/* ---- Sequences (ports of tests/startup_test.py) ------------------------- */

static void test_scaled_preserves_and_waits(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load scaled[] = {
		{ "scaled-video", READY "scaled_capture=1\nhdmi_ready=0\n", 0, 0 },
	};

	/* Capture mode is loaded and HDMI is still coming up: wait, load nothing. */
	preload(s, READY "hdmi_ready=0\n");
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == GC573_STARTUP_WAITING);
	assert(!call_count && logged("GC573 startup waiting: Waiting for the initial HDMI setup before enabling scaled capture"));
	/* HDMI is up: switch once. */
	free(gc573_startup_card(s)->text);
	gc573_startup_card(s)->text = strdup(READY "hdmi_ready=1\n");
	run_script(scaled, 1);
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == 0);
	script_done();
	assert(before_unloads == 1 && engine_unloads == 1);
	/* A healthy scaled device is preserved. */
	reset_counts();
	free(gc573_startup_card(s)->text);
	gc573_startup_card(s)->text = strdup("scaled_capture=1\ncombined_error=0\n");
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == 0 && !call_count);
	assert(logged("Scaled capture is already loaded; preserving the device."));
	/* A stopped one is not replaced automatically. */
	free(gc573_startup_card(s)->text);
	gc573_startup_card(s)->text = strdup("scaled_capture=1\ncombined_error=-110\n");
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == -EIO && !call_count);
	assert(logged("GC573 startup stopped: Scaled capture stopped; inspect its diagnostics before retrying"));
	assert(gc573_startup_card(s));
	free_startup(s);
	assert(before_unloads == 1);
	printf("scaled preserve/wait ok\n");
}

static void test_existing_stream_is_preserved(void)
{
	struct gc573_startup *s = new_startup();

	preload(s, READY);
	assert(!gc573_startup_save_checkpoint(s, 6, false));
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0 && !call_count);
	assert(logged("GC573 requested mode and RGB are already loaded; preserving the open device."));
	/* hdmi_ready absent counts as ready: the checkpoint is no longer needed. */
	assert(!has_checkpoint(s));
	free_startup(s);
	printf("existing stream ok\n");
}

static void test_switch_to_passthrough(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "passthrough-video", READY "passthrough_only=1\n", 0, 0 },
	};
	static const char *const expected[] = { "passthrough-video" };

	preload(s, READY);
	run_script(loads, 1);
	assert(gc573_startup_run(s, GC573_MODE_PASSTHROUGH) == 0);
	expect_calls(expected, 1);
	assert(before_unloads == 1);
	free_startup(s);
	printf("switch to passthrough ok\n");
}

static void test_capture_switch_relocks_splitter(void)
{
	static const char *const expected[] = {
		"splitter-tx-finish", "splitter-link-status", "board-state", "capture-wait",
	};
	static const struct { const char *gpio; unsigned int phase; } cases[] = {
		{ "0x0001fd7c", 9 }, { "0x0001fd78", 6 },
	};
	unsigned int i;

	for (i = 0; i < 2; i++) {
		struct gc573_startup *s = new_startup();
		const struct load loads[] = {
			{ "splitter-tx-finish", PASS, 0, 0 },
			{ "splitter-link-status", PASS, 0, 0 },
			{ "board-state", i ? BOARD("0x0001fd78") : BOARD("0x0001fd7c"), 0, 0 },
			{ "capture-wait", READY "hdmi_deferred=1\n", cases[i].phase, 0 },
		};

		preload(s, READY "passthrough_only=1\nexternal_phase=3\nexternal_error=0\n");
		run_script(loads, 4);
		assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
		expect_calls(expected, 4);
		assert(call_phases[3] == cases[i].phase);
		assert(checkpoint(s).next == cases[i].phase && checkpoint(s).pending);
		assert(before_unloads == 1);
		free_startup(s);
	}
	printf("capture switch ok\n");
}

static void test_failed_passthrough_is_not_reset(void)
{
	struct gc573_startup *s = new_startup();

	preload(s, READY "passthrough_only=1\nexternal_phase=3\nexternal_error=-110\n");
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM && !call_count);
	assert(logged("did not finish"));
	free_startup(s);

	/* Incomplete output programming is not the checked format rejection. */
	s = new_startup();
	preload(s, READY "passthrough_only=1\nexternal_phase=3\nexternal_error=-95\n"
		"external_video_phase=8\nexternal_video_last_reg=0xc1\n");
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM && !call_count);
	assert(logged("Passthrough initialization did not finish; inspect diagnostics before switching"));
	free_startup(s);
	printf("failed passthrough ok\n");
}

static void test_recovery_after_format_rejection(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "splitter-tx-finish", PASS, 0, 0 }, { "splitter-link-status", PASS, 0, 0 },
		{ "board-state", BOARD("0x0001fd7c"), 0, 0 },
		{ "capture-wait", READY "hdmi_deferred=1\n", 9, 0 },
	};

	preload(s, READY "passthrough_only=1\nexternal_phase=3\nexternal_error=-95\n"
		"external_video_phase=7\nexternal_video_last_reg=0x13\n"
		"external_video_expected=0x00\nexternal_video_observed=0x00\n"
		"external_last_status=0x00000004\n");
	run_script(loads, 4);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
	script_done();
	assert(checkpoint(s).next == 9);
	free_startup(s);
	printf("format rejection recovery ok\n");
}

static void test_prepared_input_needs_no_chip_resets(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", INPUT, 0, 0 }, { "capture-video", READY, 0, 0 },
	};
	static const char *const expected[] = { "fpga-status", "capture-video" };

	assert(!gc573_startup_save_checkpoint(s, 18, false));
	run_script(loads, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
	expect_calls(expected, 2);
	assert(!has_checkpoint(s));
	assert(logged("GC573 native capture and RGB lighting are ready."));
	assert(gc573_startup_card(s) && unloads == 1 && !before_unloads);
	free_startup(s);
	printf("prepared input ok\n");
}

static void test_unknown_board_state_stops_before_writes(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0xffffffff"), 0, 0 },
	};

	run_script(loads, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM);
	script_done();
	assert(logged("GC573 startup stopped: Partially initialized card without a startup checkpoint; refusing cold resets"));
	assert(!gc573_startup_card(s));
	free_startup(s);
	printf("unknown board state ok\n");
}

static void test_failed_calibration_cannot_enable_dma(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f850"), 0, 0 },
		{ "receiver-id", PASS, 0, 0 }, { "receiver-init", PASS, 0, 0 },
		{ "receiver-calibrate", "cal_error=-110\ncal_completion_seen=0\n", 0, 0 },
	};

	run_script(loads, 5);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EIO);
	script_done();
	assert(logged("GC573 startup stopped: cal_error: expected 0, got -110"));
	/* The interrupted writing phase blocks automatic replay. */
	assert(checkpoint(s).next == 2 && checkpoint(s).pending);
	run_script((const struct load[]){ { "fpga-status", "", 0, 0 },
					   { "board-state", BOARD("0x0001fd7c"), 0, 0 } }, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM);
	assert(logged("A hardware-writing startup phase was interrupted; automatic replay refused"));
	free_startup(s);
	printf("failed calibration ok\n");
}

static void test_hardware_error_is_not_hidden(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", INPUT, 0, 0 },
		{ "capture-video", READY "capture_error=-110\n", 0, 0 },
	};
	static const struct load failing[] = { { "fpga-status", NULL, 0, -ENODEV } };

	run_script(loads, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EIO);
	assert(logged("capture_error: expected 0, got -110"));
	/* The failed capture device stays loaded for its diagnostics. */
	assert(gc573_startup_card(s));
	free_startup(s);

	s = new_startup();
	run_script(failing, 1);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -ENODEV);
	assert(logged("GC573 startup stopped: --fpga-status: card load failed: No such device (-19)"));
	free_startup(s);
	printf("hardware errors ok\n");
}

static void test_link_waits(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load drop[] = {
		{ "splitter-link-status", PASS "splitter_link_tx1_reg03=0x17\nsplitter_link_rx13=0xbf\nsplitter_link_rx19=0x30\n", 0, 0 },
		{ "splitter-link-status", PASS "splitter_link_tx1_reg03=0x9f\nsplitter_link_rx13=0xbf\nsplitter_link_rx19=0xb0\n", 0, 0 },
	};
	struct load idle[10];
	const char *message;
	unsigned int i;

	/* test_link_wait_handles_lock_drop_after_activation */
	run_script(drop, 2);
	assert(!gc573_startup_wait_splitter(s, false));
	script_done();
	assert(sleeps == 1 && unloads == 2);
	/* test_wait_is_bounded_and_uses_only_status_reads */
	for (i = 0; i < 10; i++)
		idle[i] = (struct load){ "splitter-link-status", PASS, 0, 0 };
	reset_counts();
	run_script(idle, 10);
	assert(gc573_startup_wait_splitter(s, false) == -1);
	script_done();
	assert(gc573_startup_failure(s, &message) == GC573_FAILED_WAIT);
	assert(!strcmp(message, "Waiting for HDMI link lock") && sleeps == 9);
	/* Source power only needs RX 0x13 bit 0. */
	reset_counts();
	run_script((const struct load[]){ { "splitter-link-status", PASS "splitter_link_rx13=0x01\n", 0, 0 } }, 1);
	assert(!gc573_startup_wait_splitter(s, true) && !sleeps);
	/* A failed status read stops the wait. */
	reset_counts();
	run_script((const struct load[]){ { "splitter-link-status", "splitter_link_error=-110\n", 0, 0 } }, 1);
	assert(gc573_startup_wait_splitter(s, false) == -1);
	assert(gc573_startup_failure(s, &message) == GC573_FAILED_STEP);
	free_startup(s);
	printf("link waits ok\n");
}

static void test_deferred_handoff_does_not_replay(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001fd7c"), 0, 0 },
		{ "capture-wait", READY "hdmi_deferred=1\n", 14, 0 },
	};

	/* --splitter-port1-output is phase 14. */
	assert(!gc573_startup_save_checkpoint(s, 14, false));
	run_script(loads, 3);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
	script_done();
	assert(logged("Resuming checked startup at phase 14"));
	assert(logged("GC573 devices and RGB are ready; HDMI setup continues in the background."));
	assert(checkpoint(s).next == 14 && checkpoint(s).pending);
	free_startup(s);

	/* test_partial_write_failure_blocks_automatic_replay */
	s = new_startup();
	assert(!gc573_startup_save_checkpoint(s, 14, true));
	run_script(loads, 2);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM);
	script_done();
	assert(logged("interrupted"));
	free_startup(s);
	printf("deferred handoff ok\n");
}

static void test_cold_plan(void)
{
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f850"), 0, 0 },
		COLD_PREFIX, { "capture-wait", READY "hdmi_deferred=1\n", 6, 0 },
	};
	static const char *const expected[] = {
		"fpga-status", "board-state", "receiver-id", "receiver-init", "receiver-calibrate",
		"splitter-startup", "splitter-prepare", "splitter-tx-finish", "capture-wait",
	};
	struct gc573_startup *s = new_startup();

	run_script(loads, 9);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0);
	expect_calls(expected, 9);
	assert(checkpoint(s).next == 6 && checkpoint(s).pending);
	assert(gc573_startup_card(s) && !before_unloads);
	free_startup(s);

	/* Passthrough loads its own device at the same handoff. */
	s = new_startup();
	run_script((const struct load[]){
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f850"), 0, 0 },
		COLD_PREFIX, { "passthrough-video", READY "passthrough_only=1\n", 0, 0 },
	}, 9);
	assert(gc573_startup_run(s, GC573_MODE_PASSTHROUGH) == 0);
	script_done();
	assert(checkpoint(s).next == 6 && checkpoint(s).pending);
	free_startup(s);
	printf("cold plan ok\n");
}

static void test_scaled_cold_start(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f850"), 0, 0 },
		COLD_PREFIX,
		{ "capture-wait-scaled", READY "scaled_capture=1\nhdmi_ready=0\nhdmi_deferred=1\n", 6, 0 },
	};

	/* One load at the phase-6 handoff; no later --scaled-video reload. */
	run_script(loads, 9);
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == 0);
	script_done();
	assert(checkpoint(s).next == 6 && checkpoint(s).pending);
	free_startup(s);

	/* test_scaled_resume_after_phase_six_keeps_two_step_start */
	s = new_startup();
	assert(!gc573_startup_save_checkpoint(s, 9, false));
	run_script((const struct load[]){
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f958"), 0, 0 },
		{ "capture-wait", READY "hdmi_deferred=1\nhdmi_ready=0\n", 9, 0 },
	}, 3);
	assert(gc573_startup_run(s, GC573_MODE_SCALED) == GC573_STARTUP_WAITING);
	script_done();
	assert(!strcmp(calls[2], "capture-wait"));
	free_startup(s);
	printf("scaled cold start ok\n");
}

static void test_experimental(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = {
		{ "fpga-status", "", 0, 0 }, { "board-state", BOARD("0x0001f850"), 0, 0 },
		COLD_PREFIX,
		{ "capture-wait-144hz", READY "capture_experimental_144hz=1\nscaled_capture=1\nhdmi_deferred=1\n", 6, 0 },
	};

	/* test_experimental_cold_plan_hands_off_six_before_restricted_video */
	run_script(loads, 9);
	assert(gc573_startup_run(s, GC573_MODE_EXPERIMENTAL_144HZ) == 0);
	script_done();
	assert(checkpoint(s).next == 6 && checkpoint(s).pending);

	/* test_experimental_restart_preserves_waiting_device_and_stops_errors */
	free(gc573_startup_card(s)->text);
	gc573_startup_card(s)->text = strdup(READY "capture_experimental_144hz=1\nscaled_capture=1\n"
					     "hdmi_ready=0\nhdmi_error=0\ncombined_error=0\n");
	reset_counts();
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_EXPERIMENTAL_144HZ) == 0 && !call_count);
	assert(logged("Experimental input-only capture is already loaded; preserving the device."));
	free(gc573_startup_card(s)->text);
	gc573_startup_card(s)->text = strdup(READY "capture_experimental_144hz=1\nscaled_capture=1\n"
					     "hdmi_ready=0\nhdmi_error=-110\ncombined_error=0\n");
	assert(gc573_startup_run(s, GC573_MODE_EXPERIMENTAL_144HZ) < 0 && !call_count);
	assert(logged("Experimental input initialization stopped; automatic replay refused"));
	free_startup(s);

	/* test_experimental_rejects_later_checkpoint_without_marking_pending */
	s = new_startup();
	assert(!gc573_startup_save_checkpoint(s, 14, false));
	run_script((const struct load[]){ { "fpga-status", "", 0, 0 },
					   { "board-state", BOARD("0x0001fd7c"), 0, 0 } }, 2);
	assert(gc573_startup_run(s, GC573_MODE_EXPERIMENTAL_144HZ) == -EPERM);
	script_done();
	assert(logged("Experimental cold handoff requires checked phase6, not a later checkpoint"));
	assert(checkpoint(s).next == 14 && !checkpoint(s).pending);
	free_startup(s);

	/* test_experimental_refuses_to_replace_a_different_active_profile */
	s = new_startup();
	preload(s, READY);
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_EXPERIMENTAL_144HZ) == -EBUSY && !call_count);
	assert(logged("A different capture profile is already loaded; do not replace an active device"));
	free_startup(s);
	printf("experimental ok\n");
}

static void test_restart_preserves_waiting_device(void)
{
	struct gc573_startup *s = new_startup();

	preload(s, READY "hdmi_ready=0\ncapture_error=-67\n");
	assert(!gc573_startup_save_checkpoint(s, 6, true));
	run_script(NULL, 0);
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == 0 && !call_count);
	assert(checkpoint(s).pending);
	free_startup(s);
	printf("restart preserves waiting device ok\n");
}

static void test_probe(void)
{
	struct gc573_startup *s = new_startup();
	static const struct load loads[] = { { "receiver-id", "stage=x\nblock_error=0\n", 0, 0 } };
	char *text = NULL;
	size_t length;
	FILE *out;

	out = open_memstream(&text, &length);
	assert(gc573_startup_probe(s, "capture-video", out) == -EINVAL);
	assert(gc573_startup_probe(s, "capture-wait", out) == -EINVAL);
	assert(gc573_startup_probe(s, "start", out) == -EINVAL);
	assert(gc573_startup_probe(s, "--receiver-id", out) == -EINVAL);
	assert(gc573_startup_probe(s, "bogus", out) == -EINVAL);
	run_script(loads, 1);
	assert(!gc573_startup_probe(s, "receiver-id", out));
	fclose(out);
	assert(!strcmp(text, "stage=x\nblock_error=0\nGPIO startup changes persist after unload; "
		     "only one receiver read is attempted.\n"));
	free(text);
	assert(!live_cards && !before_unloads && !gc573_startup_card(s));

	preload(s, READY);
	out = open_memstream(&text, &length);
	run_script(NULL, 0);
	assert(gc573_startup_probe(s, "identity", out) == -EBUSY && !call_count);
	fclose(out);
	free(text);
	free_startup(s);
	assert(before_unloads == 1);
	printf("probe ok\n");
}

int main(void)
{
	const char *tmp = getenv("TMPDIR");

	snprintf(state_root, sizeof(state_root), "%s/gc573-startup-XXXXXX", tmp ? tmp : "/tmp");
	assert(mkdtemp(state_root));
	gc573_startup_sleep_ms = test_sleep;
	test_fields();
	test_decisions();
	test_modes();
	test_checkpoint();
	test_scaled_preserves_and_waits();
	test_existing_stream_is_preserved();
	test_switch_to_passthrough();
	test_capture_switch_relocks_splitter();
	test_failed_passthrough_is_not_reset();
	test_recovery_after_format_rejection();
	test_prepared_input_needs_no_chip_resets();
	test_unknown_board_state_stops_before_writes();
	test_failed_calibration_cannot_enable_dma();
	test_hardware_error_is_not_hidden();
	test_link_waits();
	test_deferred_handoff_does_not_replay();
	test_cold_plan();
	test_scaled_cold_start();
	test_experimental();
	test_restart_preserves_waiting_device();
	test_probe();
	{
		char command[PATH_MAX + 16];

		snprintf(command, sizeof(command), "rm -rf '%s'", state_root);
		assert(!system(command));
	}
	printf("startup_test passed\n");
	return 0;
}
