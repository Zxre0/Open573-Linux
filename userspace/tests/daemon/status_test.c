// SPDX-License-Identifier: GPL-2.0-only
// Status text of daemon/status.c: keys, order and exact number formats.
// Built and run by tools/test.sh.
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "card.h"

struct fake_hw {
	struct gc573_hw hw;
	uint32_t regs[GC573_BAR_BYTES / 4];
};

static uint32_t fake_read32(struct gc573_hw *hw, unsigned int offset)
{
	struct fake_hw *f = (struct fake_hw *)hw;

	assert(offset < GC573_BAR_BYTES && !(offset & 3));
	return f->regs[offset / 4];
}

static uint8_t fake_read8(struct gc573_hw *hw, unsigned int offset)
{
	struct fake_hw *f = (struct fake_hw *)hw;

	assert(offset < GC573_BAR_BYTES);
	return f->regs[offset / 4] >> (8 * (offset & 3));
}

static const struct gc573_hw_ops fake_ops = {
	.read32 = fake_read32,
	.read8 = fake_read8,
};

static struct fake_hw fake = { .hw = { .ops = &fake_ops } };

/* Local stub: the real one lives in engine.c. */
static unsigned int engine_calls;
static struct gc573_engine *engine_seen;
void gc573_engine_status(struct gc573_engine *engine, FILE *out)
{
	engine_calls++;
	engine_seen = engine;
	fputs("engine_stub=1\n", out);
}

static char *render(struct gc573_card *card)
{
	char *text = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&text, &size);

	assert(out);
	gc573_card_status(card, out);
	assert(!fclose(out));
	assert(text && strlen(text) == size);
	return text;
}

static char *hex(const unsigned char *bytes, size_t count)
{
	char *text = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&text, &size);

	assert(out);
	gc573_print_hex(out, bytes, count);
	assert(!fclose(out));
	return text;
}

static struct gc573_card *new_card(void)
{
	struct gc573_card *card = calloc(1, sizeof(*card));

	assert(card);
	card->hw = &fake.hw;
	card->options.splitter_tx_port = 1;
	return card;
}

/* LINE (with its newline) occurs in TEXT; returns where, for order checks. */
static const char *has(const char *text, const char *line)
{
	const char *at = text;
	size_t n = strlen(line);

	while ((at = strstr(at, line))) {
		if (at == text || at[-1] == '\n')
			return at;
		at += n;
	}
	fprintf(stderr, "missing line: %s\n--- text ---\n%s", line, text);
	assert(0);
	return NULL;
}

static void lacks(const char *text, const char *key)
{
	if (strstr(text, key)) {
		fprintf(stderr, "unexpected: %s\n--- text ---\n%s", key, text);
		assert(0);
	}
}

static void test_print_hex(void)
{
	unsigned char bytes[16];
	unsigned int i;
	char *text;

	for (i = 0; i < 16; i++)
		bytes[i] = i * 0x11;
	bytes[10] = 0xab;
	text = hex(bytes, 0);
	assert(!strcmp(text, ""));
	free(text);
	text = hex(bytes, 1);
	assert(!strcmp(text, "00"));
	free(text);
	text = hex(bytes, 16);
	assert(!strcmp(text, "00 11 22 33 44 55 66 77 88 99 ab bb cc dd ee ff"));
	free(text);
}

static void test_zeroed(void)
{
	struct gc573_card *card = new_card();
	char *text;

	card->initial_command = 0x0406;
	card->mmio_writes = 3;
	card->start_read_max_us = 1234;
	card->start_read_late = 2;
	text = render(card);
	assert(!strcmp(text,
		"stage=pci-diagnostics-only\nvideo_capture=unimplemented\n"
		"initial_pci_command=0x0406\nbar0_bytes=0x80000\n"
		"mmio_writes=3\nsampled_registers=0\n"
		"driver=gc573d\nversion=" GC573D_VERSION "\n"
		"start_read_max_us=1234\nstart_read_late=2\n"));
	assert(!engine_calls);
	free(text);
	free(card);
}

static void test_read_offsets(void)
{
	struct gc573_card *card = new_card();
	const char *a, *b, *c;
	char *text;

	card->options.read_count = 2;
	card->options.read_offsets[0] = 0x1004;
	card->options.read_offsets[1] = 0x40;
	card->samples[0] = 0x3af;
	card->samples[1] = 0xdeadbeef;
	text = render(card);
	a = has(text, "sampled_registers=2\n");
	b = has(text, "bar0[0x00001004]=0x000003af\n");
	c = has(text, "bar0[0x00000040]=0xdeadbeef\n");
	assert(a < b && b < c && c < has(text, "driver=gc573d\n"));
	free(text);
	free(card);
}

static void test_probe_signal(void)
{
	struct gc573_card *card = new_card();
	const char *a, *b, *c;
	char *text;

	card->options.probe_signal = true;
	card->signal_error = -110;
	card->signal.valid = 0x1f | (1U << 5);
	card->signal.transactions = 9;
	card->signal.last_subaddr = 0x35;
	card->signal.last.status = 0x105;
	card->signal.bank = 2;
	memcpy(card->signal.id, "\x02\x6a\x6a\x01", 4);
	card->signal.port0 = 0x09;
	card->signal.port1 = 0x01;
	card->signal.sync = 0x80;
	card->signal.controls[0].subaddr = 0x35;
	card->signal.controls[0].length = 2;
	card->signal.controls[0].data[0] = 0x11;
	card->signal.controls[0].data[1] = 0x0f;
	card->signal.controls[1].subaddr = 0x40; /* not valid: not printed */
	card->signal.controls[1].length = 1;
	text = render(card);
	has(text, "stage=receiver-signal-status\n");
	a = has(text, "signal_error=-110\n");
	has(text, "signal_valid_mask=0x3f\n");
	has(text, "signal_last_subaddr=0x35\n");
	has(text, "signal_last_status=0x00000105\n");
	has(text, "receiver_bank=0x02\n");
	b = has(text, "receiver_id=02 6a 6a 01\n");
	has(text, "receiver_reg13=0x09\nport0_5v=1\nport0_clock_valid=1\n");
	has(text, "receiver_reg16=0x01\nport1_5v=1\nport1_clock_valid=0\n");
	has(text, "receiver_reg19=0x80\nscdt=1\n");
	c = has(text, "receiver_reg35=0x11\nreceiver_reg36=0x0f\nreceiver_selected_port=1\n");
	assert(a < b && b < c);
	lacks(text, "receiver_reg40=");
	free(text);
	free(card);
}

static void test_probe_sink(void)
{
	struct gc573_card *card = new_card();
	unsigned int i;
	char *text;

	card->options.probe_sink = true;
	card->sink_error = -5;
	card->sink.bytes = 20;
	card->sink.status = 0x4;
	card->sink.cleanup_error = -71;
	for (i = 0; i < 20; i++)
		card->sink.edid[i] = i;
	text = render(card);
	has(text, "sink_error=-5\nsink_phase=0\n");
	has(text, "sink_bytes=20\n");
	has(text, "sink_status=0x04\nsink_last_reg=0x00\nsink_restored=0\nsink_cleanup_error=-71\n");
	has(text, "sink_edid[000]=00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f\n");
	/* "%16ph" always printed 16 bytes, even past sink_bytes. */
	has(text, "sink_edid[010]=10 11 12 13 00 00 00 00 00 00 00 00 00 00 00 00\n");
	lacks(text, "sink_edid[020]");
	free(text);
	free(card);
}

static void test_capture_video(void)
{
	struct gc573_card *card = new_card();
	struct gc573_engine *engine = (struct gc573_engine *)&fake;
	const char *a, *b;
	char *text;

	engine_calls = 0;
	card->options.capture_video = true;
	card->options.hdmi_start_phase = 6;
	card->capture = engine;
	card->hdmi_ready = true;
	card->hdmi.phase = 14;
	card->hdmi.error = -67;
	card->hdmi.receiver_video.width = 2560;
	card->passthrough_error = -19;
	card->passthrough.tx_status = 0x3;
	text = render(card);
	has(text, "stage=v4l2-capture\nvideo_capture=v4l2-rgb24\n");
	has(text, "hdmi_deferred=1\nhdmi_ready=1\nhdmi_phase=14\nhdmi_waiting=0\nhdmi_error=-67\n");
	has(text, "hdmi_receiver_width=2560\n");
	a = has(text, "passthrough_startup_error=-19\n");
	has(text, "passthrough_startup_tx_status=0x03\n");
	b = has(text, "engine_stub=1\n");
	assert(a < b && b < has(text, "driver=gc573d\n"));
	assert(engine_calls == 1 && engine_seen == engine);
	free(text);

	/* capture_once alone: no HDMI lines, but the engine still reports. */
	memset(&card->options, 0, sizeof(card->options));
	card->options.capture_once = true;
	text = render(card);
	has(text, "stage=fpga-single-frame\nvideo_capture=experimental-single-frame\n");
	lacks(text, "hdmi_ready=");
	assert(engine_calls == 2);
	free(text);
	free(card);
}

static void test_scaled_capture(void)
{
	struct gc573_card *card = new_card();
	char *text;

	card->options.scaled_capture = true;
	card->combined_error = -11;
	card->external.error = -22;
	fake.regs[0x1004 / 4] = 0x3af;
	fake.regs[0x1008 / 4] = 1440;
	fake.regs[0x100c / 4] = 2560;
	fake.regs[0x1088 / 4] = 0x10;
	text = render(card);
	has(text, "passthrough_only=0\nexternal_phase=0\nexternal_error=-22\n");
	has(text, "scaled_capture=1\ncombined_phase=0\ncombined_error=-11\ncombined_ready=0\n");
	has(text, "combined_fpga_status=0x3af\ncombined_fpga_width=1440\n"
		  "combined_fpga_height=2560\ncombined_fpga_packing=0x10\n");
	has(text, "combined_output_waiting=0\ncombined_output_tx_status=0x00\n");
	free(text);
	free(card);
}

static void test_splitter_hex(void)
{
	struct gc573_card *card = new_card();
	unsigned int i;
	char *text;

	card->options.program_splitter_timing = true;
	card->options.probe_splitter_edid = true;
	card->splitter_timing.values.ticks = 7;
	memcpy(card->splitter_timing.values.bytes, "\x01\x02\x03\xfe\xff", 5);
	card->splitter_timing.before_valid = 0x3;
	card->splitter_edid.bytes_read = 20;
	for (i = 0; i < 20; i++)
		card->splitter_edid.data[i] = 0xa0 + i;
	card->splitter.id_valid = 1;
	memcpy(card->splitter.id, "\x53\x49\x49\x01", 4);
	text = render(card);
	has(text, "splitter_timing_ticks=7\nsplitter_timing_targets=01 02 03 fe ff\n"
		  "splitter_timing_before_valid=0x3\nsplitter_timing_after_valid=0x0\n");
	has(text, "splitter_timing_before[1]=0x00\n");
	has(text, "splitter_edid[00]=a0 a1 a2 a3 a4 a5 a6 a7 a8 a9 aa ab ac ad ae af\n");
	/* "%*ph" with min(16, bytes_read - i): a short last line. */
	has(text, "splitter_edid[10]=b0 b1 b2 b3\n");
	has(text, "splitter_error=0\nsplitter_i2c_address=0x2c\n");
	has(text, "splitter_id=53 49 49 01\n");
	free(text);
	free(card);
}

static void test_inspect_access(void)
{
	struct gc573_card *card = new_card();
	char *text;

	card->options.inspect_access = true;
	card->access_byte[0] = 0x15;
	card->access_word[0] = 0x20201015;
	text = render(card);
	has(text, "stage=register-access-check\n");
	has(text, "access[0x0000]: byte=0x15 dword=0x20201015\n");
	has(text, "access[0x01a4]: byte=0x00 dword=0x00000000\n");
	free(text);
	free(card);
}

int main(void)
{
	test_print_hex();
	test_zeroed();
	test_read_offsets();
	test_probe_signal();
	test_probe_sink();
	test_capture_video();
	test_scaled_capture();
	test_splitter_hex();
	test_inspect_access();
	puts("status_test: ok");
	return 0;
}
