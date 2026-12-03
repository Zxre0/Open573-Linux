// SPDX-License-Identifier: GPL-2.0-only
/* card.c against a register-array fake (tests/daemon/fake_card_hw.h).
 *
 * tools/test.sh builds it twice: with the real engine and status text (the
 * fake card cannot satisfy the engine, so capture loads fail), and with
 * -DCARD_TEST_STUB_ENGINE for a stand-in engine that registers, to exercise
 * the HDMI worker and the unload order.
 *
 * card.c is included rather than linked so its static callbacks can be
 * called directly.
 */
#include "card.c"
#include <assert.h>
#include <stdarg.h>
#include <stdio.h>
#include "fake_card_hw.h"
#include "startup_internal.h"

static pthread_mutex_t log_mutex = PTHREAD_MUTEX_INITIALIZER;
static char log_text[1 << 16];

void gc573_log(int priority, const char *format, ...)
{
	char line[1024];
	va_list args;

	va_start(args, format);
	vsnprintf(line, sizeof(line), format, args);
	va_end(args);
	pthread_mutex_lock(&log_mutex);
	if (strlen(log_text) + strlen(line) + 2 < sizeof(log_text)) {
		strcat(log_text, line);
		strcat(log_text, "\n");
	}
	pthread_mutex_unlock(&log_mutex);
	fprintf(stderr, "  log<%d> %s\n", priority, line);
}

static unsigned int log_count(const char *needle)
{
	unsigned int count = 0;
	const char *p;

	pthread_mutex_lock(&log_mutex);
	for (p = log_text; (p = strstr(p, needle)); p++)
		count++;
	pthread_mutex_unlock(&log_mutex);
	return count;
}

static void log_clear(void)
{
	pthread_mutex_lock(&log_mutex);
	log_text[0] = 0;
	pthread_mutex_unlock(&log_mutex);
}

#ifdef CARD_TEST_STUB_ENGINE
/* Registers unless told otherwise; records the card state seen at destroy. */
struct gc573_engine {
	struct gc573_card *card;
	bool registered;
	int error;
};
static bool stub_register = true;
static int stub_error;
static unsigned int stub_created, stub_destroyed;
static bool stub_ready_at_destroy, stub_worker_at_destroy;

struct gc573_engine *gc573_engine_create(struct gc573_hw *hw,
	const struct gc573_block_io *io, bool stream, bool native_1440p,
	bool experimental_144hz)
{
	struct gc573_engine *e = calloc(1, sizeof(*e));

	(void)hw;
	(void)native_1440p;
	(void)experimental_144hz;
	assert(e);
	e->card = io->ctx;
	e->registered = stream && stub_register;
	e->error = stub_error;
	/* The engine gets the control lock and readiness gate. */
	assert(io->ready && io->control_lock && io->control_unlock && io->start_read);
	assert(io->owned_irq_mask == 0x22);
	stub_created++;
	return e;
}

void gc573_engine_destroy(struct gc573_engine *e)
{
	stub_ready_at_destroy = __atomic_load_n(&e->card->hdmi_ready, __ATOMIC_ACQUIRE);
	stub_worker_at_destroy = e->card->hdmi_thread_started;
	stub_destroyed++;
	free(e);
}

int gc573_engine_error(struct gc573_engine *e) { return e->error; }
bool gc573_engine_registered(struct gc573_engine *e) { return e->registered && !e->error; }
void gc573_engine_status(struct gc573_engine *e, FILE *out)
{
	fprintf(out, "capture_error=%d\ncapture_video_registered=%u\n", e->error, e->registered);
}
#endif

static struct fake_hw *fake;

static uint64_t elapsed_ms(uint64_t start)
{
	return (gc573_now_ns() - start) / 1000000ULL;
}

static int load(const struct gc573_options *o, struct gc573_card **card)
{
	return gc573_card_load(&fake->hw, o, card);
}

static struct gc573_options capture(unsigned int phase)
{
	struct gc573_options o = { .capture_video = true, .hdmi_start_phase = phase };

	return o;
}

/* Each rejected combination fails before any register access. */
static void expect_invalid(struct gc573_options o)
{
	struct gc573_card *card = (void *)1;

	fake->reads = fake->writes = 0;
	assert(load(&o, &card) == -EINVAL);
	assert(!card);
	assert(!fake->reads && !fake->writes);
}

static void test_option_validation(void)
{
	struct gc573_options o;
	struct gc573_card *card;
	unsigned int i;

	fake_init(fake);
	/* experimental_144hz needs scaled capture streaming, from phase 0 or 6. */
	expect_invalid((struct gc573_options){ .experimental_144hz = true });
	expect_invalid((struct gc573_options){ .experimental_144hz = true, .capture_video = true });
	expect_invalid((struct gc573_options){ .experimental_144hz = true, .scaled_capture = true });
	o = capture(9);
	o.scaled_capture = o.experimental_144hz = true;
	expect_invalid(o);
	/* Passthrough and scaled need capture_video; only scaled may defer, at 6. */
	expect_invalid((struct gc573_options){ .passthrough_only = true });
	expect_invalid((struct gc573_options){ .scaled_capture = true });
	o = capture(6);
	o.passthrough_only = true;
	expect_invalid(o);
	o = capture(7);
	o.scaled_capture = true;
	expect_invalid(o);
	o = capture(0);
	o.passthrough_only = o.scaled_capture = true;
	expect_invalid(o);
	/* A deferred phase needs capture_video and must lie in 6..18. */
	expect_invalid((struct gc573_options){ .hdmi_start_phase = 6 });
	expect_invalid(capture(5));
	expect_invalid(capture(19));
	expect_invalid((struct gc573_options){ .capture_once = true, .hdmi_start_phase = 6 });
	/* At most one action. */
	expect_invalid((struct gc573_options){ .probe_receiver = true, .probe_signal = true });
	expect_invalid((struct gc573_options){ .capture_once = true, .capture_video = true });
	expect_invalid((struct gc573_options){ .inspect_access = true, .probe_i2c = true });
	/* Explicit reads: at most 16, aligned, inside BAR0. */
	o = (struct gc573_options){ .read_count = GC573_MAX_READS + 1 };
	expect_invalid(o);
	o = (struct gc573_options){ .read_count = 1, .read_offsets = { 2 } };
	expect_invalid(o);
	o = (struct gc573_options){ .read_count = 1, .read_offsets = { GC573_BAR_BYTES } };
	expect_invalid(o);
	assert(log_count("Invalid 32-bit read offset 0x80000"));

	/* Valid edges reach the hardware. */
	o = (struct gc573_options){ .read_count = GC573_MAX_READS };
	for (i = 0; i < GC573_MAX_READS; i++)
		o.read_offsets[i] = GC573_BAR_BYTES - 4 - 4 * i;
	assert(!load(&o, &card));
	assert(card->samples[0] == 0xffffffff);
	gc573_card_unload(card);

	/* A device whose bus mastering was already on is not taken over. */
	fake->command = 0x6;
	o = (struct gc573_options){ .read_count = 1 };
	card = (void *)1;
	assert(load(&o, &card) == -EBUSY && !card);
	assert(log_count("Bus mastering already enabled; refusing takeover"));
	fake->command = 0x2;
	assert(!load(&o, &card));
	assert(card->initial_command == 0x2);
	gc573_card_unload(card);
	printf("option validation ok\n");
}

static void test_diagnostics(void)
{
	struct gc573_options o = { .read_count = 2, .read_offsets = { 0, 0x10 } };
	struct gc573_card *card;
	char *text = NULL;
	size_t length;
	FILE *out;

	fake_init(fake);
	fake->regs[0] = GC573_FPGA_ID;
	fake->regs[0x10 / 4] = 0x12345678;
	assert(!load(&o, &card));
	assert(!gc573_card_engine(card));
	assert(card->samples[0] == GC573_FPGA_ID && card->samples[1] == 0x12345678);
	assert(card->options.splitter_tx_port == 1);
	out = open_memstream(&text, &length);
	gc573_card_status(card, out);
	fclose(out);
	assert(strstr(text, "stage=pci-diagnostics-only\n"));
	assert(strstr(text, "bar0[0x00000000]=0x20201015\n"));
	assert(strstr(text, "bar0[0x00000010]=0x12345678\n"));
	free(text);
	gc573_card_unload(card);

	/* The access-width comparison only reads. */
	fake_init(fake);
	fake->regs[0x108 / 4] = 0xaabbccdd;
	o = (struct gc573_options){ .inspect_access = true };
	assert(!load(&o, &card));
	assert(card->access_word[1] == 0xaabbccdd && card->access_byte[1] == 0xdd);
	assert(!fake->writes && !card->mmio_writes);
	gc573_card_unload(card);

	/* First I2C/block experiments only run on the observed FPGA image. */
	fake->regs[0] = 0x20201016;
	o = (struct gc573_options){ .probe_i2c = true };
	assert(!load(&o, &card));
	assert(card->i2c_error == -ENODEV && !fake->writes);
	gc573_card_unload(card);
	o = (struct gc573_options){ .probe_block = true };
	assert(!load(&o, &card));
	assert(card->block_error == -ENODEV && !fake->writes);
	gc573_card_unload(card);
	printf("diagnostic loads ok\n");
}

/* The status text of a load starts with its stage and is complete lines. */
static void status_check(struct gc573_card *card)
{
	char *text = NULL;
	size_t length;
	FILE *out = open_memstream(&text, &length);

	gc573_card_status(card, out);
	fclose(out);
	assert(!strncmp(text, "stage=", 6) && length && text[length - 1] == '\n');
	free(text);
}

/* Every load-probe.sh mode passes validation and loads against an absent card. */
static void test_every_mode(void)
{
	static const char *const modes[] = {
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
	struct gc573_options o;
	struct gc573_card *card;
	unsigned int i;
	int ret;

	for (i = 0; i < sizeof(modes) / sizeof(modes[0]); i++) {
		uint64_t start = gc573_now_ns();

		fake_init(fake);
		assert(!gc573_startup_options(modes[i], 6, &o));
		ret = load(&o, &card);
		assert(ret != -EINVAL);
		if (o.capture_video) {
#ifdef CARD_TEST_STUB_ENGINE
			assert(!ret);
			gc573_card_unload(card);
#else
			/* The engine refuses an FPGA that does not identify. */
			assert(ret == -ENODEV);
#endif
		} else {
			/* Diagnostics, capture_once included, keep their errors
			 * in the status text and stay loaded.
			 */
			assert(!ret);
			status_check(card);
			gc573_card_unload(card);
		}
		printf("  %-24s %d in %llu ms\n", modes[i], ret,
		       (unsigned long long)elapsed_ms(start));
	}
	assert(gc573_startup_options("start", 0, &o) == -EINVAL);
	printf("every mode ok\n");
}

static void test_start_read(void)
{
	struct gc573_card *card = calloc(1, sizeof(*card));
	struct sched_param before, after;
	int policy_before, policy_after;
	unsigned int status;

	assert(card);
	fake_init(fake);
	card->hw = &fake->hw;
	log_clear();
	pthread_getschedparam(pthread_self(), &policy_before, &before);

	fake->regs[GC573_BLOCK_STATUS / 4] = GC573_BLOCK_READ_DONE;
	status = gc573_block_start_read(card);
	assert(status == GC573_BLOCK_READ_DONE);
	assert(fake->last_write_offset == GC573_BLOCK_COMMAND && fake->last_write_value == 0x08);
	assert(card->mmio_writes == 1);
	assert(card->start_read_max_us <= GC573_START_READ_TRUSTED_US);
	assert(!card->start_read_late);
	printf("  SCHED_FIFO priority for read starts: %d\n", gc573_fifo_priority);

	/* A stretched sample that already shows completion is counted and reported. */
	fake->status_delay_us = 300;
	gc573_block_start_read(card);
	assert(card->start_read_late == 1);
	assert(card->start_read_max_us >= 300);
	assert(log_count("a busy interval may have been missed") == 1);
	/* Rate-limited: counted again, not reported again. */
	gc573_block_start_read(card);
	assert(card->start_read_late == 2);
	assert(log_count("a busy interval may have been missed") == 1);
	/* A late sample without completion cannot hide a fresh result. */
	fake->regs[GC573_BLOCK_STATUS / 4] = 0;
	gc573_block_start_read(card);
	assert(card->start_read_late == 3);
	assert(log_count("a busy interval may have been missed") == 1);
	/* The maximum only grows. */
	fake->status_delay_us = 0;
	status = card->start_read_max_us;
	gc573_block_start_read(card);
	assert(card->start_read_max_us == status && card->start_read_late == 3);
	assert(card->mmio_writes == 5);

	/* The accounting itself, without timing noise. */
	gc573_start_read_account(card, 100 * 1000, GC573_BLOCK_READ_DONE);
	assert(card->start_read_late == 3);
	gc573_start_read_account(card, 101 * 1000, 0xffffffff);
	assert(card->start_read_late == 4);
	gc573_start_read_account(card, 5000000ULL * 1000, 0);
	assert(card->start_read_max_us == 5000000);
	assert(log_count("a busy interval may have been missed") == 1);

	pthread_getschedparam(pthread_self(), &policy_after, &after);
	assert(policy_before == policy_after &&
	       before.sched_priority == after.sched_priority);
	free(card);
	printf("start_read accounting ok\n");
}

static void test_polls(void)
{
	struct gc573_card *card = calloc(1, sizeof(*card));
	unsigned int status, saw_clear;
	unsigned char byte;
	uint64_t start;

	assert(card);
	fake_init(fake);
	card->hw = &fake->hw;

	/* Absent hardware stops at once. */
	saw_clear = 0;
	assert(gc573_block_wait(card, &status, &saw_clear) == -ENODEV);
	assert(status == 0xffffffff);
	/* A completion after an observed clear is fresh. */
	fake->regs[GC573_BLOCK_STATUS / 4] = GC573_BLOCK_READ_DONE;
	saw_clear = 1;
	assert(!gc573_block_wait(card, &status, &saw_clear));
	fake->regs[GC573_BLOCK_STATUS / 4] = 0;
	saw_clear = 0;
	fake->regs[GC573_BLOCK_STATUS / 4] = GC573_BLOCK_WRITE_DONE;
	saw_clear = 1;
	assert(!gc573_block_wait_write(card, &status, &saw_clear));
	/* A completion never seen clear is stale: 2 s, then a final sample. */
	fake->regs[GC573_BLOCK_STATUS / 4] = GC573_BLOCK_READ_DONE;
	saw_clear = 0;
	fake->reads = 0;
	start = gc573_now_ns();
	assert(gc573_block_wait(card, &status, &saw_clear) == -ETIMEDOUT);
	assert(elapsed_ms(start) >= 2000 && elapsed_ms(start) < 2500);
	assert(status == GC573_BLOCK_READ_DONE && fake->reads > 100);

	/* Legacy I2C: 20 ms. */
	fake->regs[(GC573_I2C_BASE + GC573_I2C_COMMAND * 4) / 4] = 0x02;
	assert(!gc573_wait_i2c(card, 0x02, 0x02, &byte) && byte == 0x02);
	start = gc573_now_ns();
	assert(gc573_wait_i2c(card, 0x02, 0x00, &byte) == -ETIMEDOUT && byte == 0x02);
	assert(elapsed_ms(start) >= 20 && elapsed_ms(start) < 200);
	gc573_write_i2c(card, GC573_I2C_DATA, 0x5a);
	assert(gc573_read_i2c(card, GC573_I2C_DATA) == 0x5a);
	assert(fake->last_write_offset == GC573_I2C_BASE + GC573_I2C_DATA * 4);
	assert(card->mmio_writes == 1);
	free(card);
	printf("register polls ok\n");
}

#ifdef CARD_TEST_STUB_ENGINE
static void test_capture_loads(void)
{
	struct gc573_options o;
	struct gc573_card *card;
	uint64_t start;

	/* Not deferred: ready at once, no worker, the startup passthrough attempt ran. */
	fake_init(fake);
	stub_created = stub_destroyed = 0;
	o = capture(0);
	assert(!load(&o, &card));
	assert(gc573_card_engine(card) == card->capture);
	assert(__atomic_load_n(&card->hdmi_ready, __ATOMIC_ACQUIRE));
	assert(!card->hdmi_thread_started);
	assert(card->passthrough_error);
	gc573_card_unload(card);
	assert(stub_destroyed == 1 && !stub_ready_at_destroy && !stub_worker_at_destroy);

	/* Deferred: the worker waits 100 ms first, and unload interrupts that wait. */
	o = capture(6);
	o.scaled_capture = true;
	assert(!load(&o, &card));
	assert(!__atomic_load_n(&card->hdmi_ready, __ATOMIC_ACQUIRE));
	assert(card->hdmi_thread_started && card->hdmi.phase == 6 && card->external.scaled);
	start = gc573_now_ns();
	gc573_card_unload(card);
	assert(elapsed_ms(start) < 50);
	assert(stub_destroyed == 2 && !stub_ready_at_destroy && !stub_worker_at_destroy);

	/* A worker that fails ends, as the kernel work did not reschedule. */
	log_clear();
	fake_init(fake);
	o = capture(0);
	o.passthrough_only = true;
	assert(!load(&o, &card));
	start = gc573_now_ns();
	while (!log_count("External HDMI phase") && elapsed_ms(start) < 5000) {
		struct timespec delay = { 0, 10000000 };

		nanosleep(&delay, NULL);
	}
	assert(log_count("External HDMI phase") == 1);
	assert(elapsed_ms(start) >= 90);
	gc573_card_unload(card);
	assert(!stub_worker_at_destroy);

	/* A stream engine that did not register leaves nothing loaded. */
	stub_register = false;
	stub_error = -ENODEV;
	card = (void *)1;
	assert(load(&o, &card) == -ENODEV && !card);
	stub_error = 0;
	assert(load(&o, &card) == -EIO && !card);
	stub_register = true;
	/* A single-frame diagnostic keeps its engine for the status text. */
	stub_error = -ETIMEDOUT;
	o = (struct gc573_options){ .capture_once = true };
	assert(!load(&o, &card));
	assert(card->capture && !gc573_card_engine(card));
	gc573_card_unload(card);
	stub_error = 0;
	assert(stub_created == stub_destroyed);
	printf("capture loads ok\n");
}
#endif

/* startup.c over the real card.c and status.c: the status keys it checks are
 * the ones status.c prints. The fake answers like an absent or idle card.
 */
static void test_startup_over_card(void)
{
	char dir[] = "/tmp/gc573-card-test-XXXXXX", command[64];
	struct gc573_startup *s;
	struct gc573_checkpoint c;
	char *text = NULL;
	size_t length;
	FILE *out;

	assert(mkdtemp(dir));
	fake_init(fake);
	s = gc573_startup_create(&fake->hw, dir, NULL, NULL);
	assert(s);
	/* bar0[0x00000040] reads 0xffffffff: neither cold nor checkpointed. */
	log_clear();
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EPERM);
	assert(log_count("Partially initialized card without a startup checkpoint; refusing cold resets"));
	assert(!gc573_startup_card(s));

	/* A cold board starts phase 0, which fails on the absent receiver. */
	fake->regs[0x40 / 4] = 0x0001f850;
	log_clear();
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EIO);
	assert(log_count("GC573 startup stopped: block_error: expected 0, got "));
	assert(gc573_startup_read_checkpoint(s, &c) == 1 && c.next == 0 && c.pending);
	assert(!gc573_startup_clear_checkpoint(s));

	/* A prepared 1080p input goes straight to the capture device. */
	fake->regs[0x1004 / 4] = 1;
	fake->regs[0x1008 / 4] = 1920;
	fake->regs[0x100c / 4] = 1080;
	log_clear();
#ifdef CARD_TEST_STUB_ENGINE
	/* The stand-in engine registers but reports no RGB state. */
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -EIO);
	assert(log_count("led_error: expected 0, got missing"));
	assert(gc573_startup_card(s) && gc573_card_engine(gc573_startup_card(s)));
	out = open_memstream(&text, &length);
	assert(gc573_startup_probe(s, "identity", out) == -EBUSY);
	fclose(out);
	free(text);
	text = NULL;
	gc573_startup_destroy(s);
	s = gc573_startup_create(&fake->hw, dir, NULL, NULL);
#else
	assert(gc573_startup_run(s, GC573_MODE_CAPTURE) == -ENODEV);
	assert(log_count("--capture-video: card load failed"));
	assert(!gc573_startup_card(s));
#endif
	out = open_memstream(&text, &length);
	assert(!gc573_startup_probe(s, "fpga-status", out));
	fclose(out);
	assert(strstr(text, "bar0[0x00001008]=0x00000780\n"));
	free(text);
	gc573_startup_destroy(s);
	snprintf(command, sizeof(command), "rm -rf '%s'", dir);
	assert(!system(command));
	printf("startup over card.c ok\n");
}

int main(void)
{
	fake = malloc(sizeof(*fake));
	assert(fake);
	test_option_validation();
	test_diagnostics();
	test_start_read();
	test_polls();
	test_every_mode();
	test_startup_over_card();
#ifdef CARD_TEST_STUB_ENGINE
	test_capture_loads();
#endif
	free(fake);
	printf("card_test passed\n");
	return 0;
}
