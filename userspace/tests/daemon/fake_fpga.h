/* SPDX-License-Identifier: GPL-2.0-only */
/* Simulated GC573 FPGA behind struct gc573_hw_ops, for daemon tests.
 *
 * Registers are plain memory except where the driver relies on behaviour:
 *   0x00c  write 1 resets video; bit 3 reads back on the second poll. Reset
 *          clears 0x1040/0x1088, restores the 60 fps timer and the red LED
 *          default, and disarms DMA.
 *   0x010  IRQ status, write-1-to-clear (bit 1 video, bit 5 audio).
 *   0x014  last completed audio buffer, 1..2.
 *   0x300  last completed video slot, encoded 1..4.
 *   0x304  bit 0 DMA enable, bits 1..4 armed slots.
 *   0x800  LED divider; with led_fail set a write leaves it zero.
 * Video DMA: once per input frame period (no faster than the 0x103c timer at
 * 148.5 MHz), when 0x1000 bit 0, 0x304 bit 0, the next slot's arm bit, a
 * valid input and bus mastering are all present, the slot's descriptor list
 * is walked through the IOVA table and filled with a pattern: each 4096-byte
 * descriptor starts with (frame number, descriptor index) as two LE words
 * and continues with byte (offset + frame) & 255.
 * Audio DMA: every 10 ms while 0x08 bit 1 is set, the next of two buffers
 * gets 480 stereo S16LE frames.
 */
#ifndef FAKE_FPGA_H
#define FAKE_FPGA_H
#include <assert.h>
#include <endian.h>
#include <errno.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/eventfd.h>
#include "gc573d.h"

#define FPGA_REGS (GC573_BAR_BYTES / 4)
#define FPGA_ALLOCS 16
#define FPGA_RED_LED 0x00000001U
#define FPGA_RED_DIVIDER 0x00000100U

struct fpga_alloc {
	void *cpu;
	uint64_t iova;
	size_t bytes;
	bool live;
};

struct fpga {
	struct gc573_hw hw;
	pthread_mutex_t lock;
	uint32_t regs[FPGA_REGS];
	struct fpga_alloc allocs[FPGA_ALLOCS];
	uint64_t next_iova;
	int irq_fd;
	bool master, reset_pending, reset_hang, led_fail, stop;
	unsigned int reset_reads, resets, bandwidth, drain;
	/* DMA model */
	pthread_t thread;
	uint64_t next_video_ns, next_audio_ns;
	unsigned int frame_no, frames, audio_no, audio_periods, audio_next;
	unsigned int overrun, audio_overrun, last_frame_bytes, max_armed;
	/* Protocol observations */
	unsigned int arms, armed_without_input, master_sets, irqs;
	unsigned char pattern[4096 + 256];
};

#define FPGA(hw) ((struct fpga *)(hw))

static uint64_t fpga_now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ULL + ts.tv_nsec;
}

static void fpga_irq(struct fpga *f)
{
	uint64_t one = 1;

	if (f->irq_fd >= 0) {
		assert(write(f->irq_fd, &one, sizeof(one)) == sizeof(one));
		f->irqs++;
	}
}

/* CPU view of [iova, iova + bytes); the whole range must be one live allocation. */
static unsigned char *fpga_translate(struct fpga *f, uint64_t iova, size_t bytes)
{
	unsigned int i;

	for (i = 0; i < FPGA_ALLOCS; i++) {
		struct fpga_alloc *a = &f->allocs[i];

		if (a->live && iova >= a->iova && iova + bytes <= a->iova + a->bytes)
			return (unsigned char *)a->cpu + (iova - a->iova);
	}
	assert(!"DMA outside any live allocation");
	return NULL;
}

static unsigned int fpga_slots_armed(uint32_t control)
{
	return __builtin_popcount((control >> 1) & 15);
}

static void fpga_reset(struct fpga *f)
{
	f->resets++;
	f->reset_pending = true;
	f->reset_reads = 0;
	f->regs[0x1040 / 4] = 0;
	f->regs[0x1088 / 4] = 0;
	f->regs[0x103c / 4] = 2475000;
	f->regs[0x1000 / 4] &= ~1U;
	f->regs[0x304 / 4] = 0;
	f->regs[0x800 / 4] = FPGA_RED_DIVIDER;
	f->regs[0x804 / 4] = FPGA_RED_LED;
}

static uint32_t fpga_read32(struct gc573_hw *hw, unsigned int offset)
{
	struct fpga *f = FPGA(hw);
	uint32_t value;

	assert(offset < GC573_BAR_BYTES && !(offset & 3));
	pthread_mutex_lock(&f->lock);
	value = f->regs[offset / 4];
	if (offset == 0x0c) {
		value = 0;
		if (f->reset_pending && !f->reset_hang && ++f->reset_reads >= 2)
			value = 8;
	}
	pthread_mutex_unlock(&f->lock);
	return value;
}

static void fpga_write32(struct gc573_hw *hw, unsigned int offset, uint32_t value)
{
	struct fpga *f = FPGA(hw);

	assert(offset < GC573_BAR_BYTES && !(offset & 3));
	assert(offset != 0 && offset != 0x64 && offset != 0x14 && offset != 0x300);
	pthread_mutex_lock(&f->lock);
	switch (offset) {
	case 0x0c:
		if (value & 1)
			fpga_reset(f);
		break;
	case 0x10:
		f->regs[offset / 4] &= ~value;
		break;
	case 0x304:
		f->regs[offset / 4] = value;
		if (value & 1) {
			f->arms++;
			if (!(f->regs[0x1004 / 4] & 1))
				f->armed_without_input++;
			if (fpga_slots_armed(value) > f->max_armed)
				f->max_armed = fpga_slots_armed(value);
		}
		break;
	case 0x800:
		f->regs[offset / 4] = f->led_fail ? 0 : value;
		break;
	default:
		f->regs[offset / 4] = value;
	}
	pthread_mutex_unlock(&f->lock);
}

static uint8_t fpga_read8(struct gc573_hw *hw, unsigned int offset)
{
	return fpga_read32(hw, offset & ~3U) >> (8 * (offset & 3));
}

static void fpga_write8(struct gc573_hw *hw, unsigned int offset, uint8_t value)
{
	struct fpga *f = FPGA(hw);
	unsigned int shift = 8 * (offset & 3);

	pthread_mutex_lock(&f->lock);
	f->regs[offset / 4] = (f->regs[offset / 4] & ~(0xffU << shift)) | (uint32_t)value << shift;
	pthread_mutex_unlock(&f->lock);
}

static int fpga_irq_enable(struct gc573_hw *hw)
{
	struct fpga *f = FPGA(hw);
	int fd = eventfd(0, EFD_CLOEXEC);

	pthread_mutex_lock(&f->lock);
	assert(f->irq_fd < 0);
	f->irq_fd = fd;
	pthread_mutex_unlock(&f->lock);
	return fd < 0 ? -errno : fd;
}

static void fpga_irq_disable(struct gc573_hw *hw)
{
	struct fpga *f = FPGA(hw);

	pthread_mutex_lock(&f->lock);
	if (f->irq_fd >= 0)
		close(f->irq_fd);
	f->irq_fd = -1;
	pthread_mutex_unlock(&f->lock);
}

static int fpga_set_master(struct gc573_hw *hw, bool enable)
{
	struct fpga *f = FPGA(hw);

	pthread_mutex_lock(&f->lock);
	f->master = enable;
	f->master_sets += enable;
	pthread_mutex_unlock(&f->lock);
	return 0;
}

static int fpga_wait_pending(struct gc573_hw *hw)
{
	struct fpga *f = FPGA(hw);
	int drained;

	pthread_mutex_lock(&f->lock);
	assert(!f->master);
	drained = f->drain;
	pthread_mutex_unlock(&f->lock);
	return drained;
}

static unsigned int fpga_bandwidth(struct gc573_hw *hw)
{
	struct fpga *f = FPGA(hw);
	unsigned int bandwidth;

	pthread_mutex_lock(&f->lock);
	bandwidth = f->bandwidth;
	pthread_mutex_unlock(&f->lock);
	return bandwidth;
}

static uint16_t fpga_initial_command(struct gc573_hw *hw)
{
	(void)hw;
	return 0x0002;
}

static int fpga_dma_alloc(struct gc573_hw *hw, size_t bytes, struct gc573_dma *out)
{
	struct fpga *f = FPGA(hw);
	size_t align = 4096, rounded = (bytes + 4095) & ~(size_t)4095;
	unsigned int i;
	void *cpu;

	while (align < bytes)
		align <<= 1;
	if (posix_memalign(&cpu, 4096, rounded))
		return -ENOMEM;
	memset(cpu, 0, rounded);
	pthread_mutex_lock(&f->lock);
	for (i = 0; i < FPGA_ALLOCS && f->allocs[i].live; i++)
		;
	assert(i < FPGA_ALLOCS);
	f->next_iova = (f->next_iova + align - 1) & ~(uint64_t)(align - 1);
	f->allocs[i] = (struct fpga_alloc) { cpu, f->next_iova, bytes, true };
	f->next_iova += rounded;
	assert(f->next_iova <= 0x100000000ULL);
	*out = (struct gc573_dma) { cpu, f->allocs[i].iova, bytes };
	pthread_mutex_unlock(&f->lock);
	return 0;
}

static void fpga_dma_free(struct gc573_hw *hw, struct gc573_dma *dma)
{
	struct fpga *f = FPGA(hw);
	unsigned int i;

	pthread_mutex_lock(&f->lock);
	assert(!f->master);
	for (i = 0; i < FPGA_ALLOCS; i++)
		if (f->allocs[i].live && f->allocs[i].iova == dma->iova)
			break;
	assert(i < FPGA_ALLOCS && f->allocs[i].cpu == dma->cpu);
	free(f->allocs[i].cpu);
	f->allocs[i].live = false;
	pthread_mutex_unlock(&f->lock);
}

static const char *fpga_name(struct gc573_hw *hw)
{
	(void)hw;
	return "0000:00:00.0";
}

static void fpga_close(struct gc573_hw *hw)
{
	(void)hw;
}

static const struct gc573_hw_ops fpga_ops = {
	.read32 = fpga_read32, .write32 = fpga_write32,
	.read8 = fpga_read8, .write8 = fpga_write8,
	.irq_enable = fpga_irq_enable, .irq_disable = fpga_irq_disable,
	.set_master = fpga_set_master, .wait_pending = fpga_wait_pending,
	.bandwidth_mbps = fpga_bandwidth, .initial_command = fpga_initial_command,
	.dma_alloc = fpga_dma_alloc, .dma_free = fpga_dma_free,
	.name = fpga_name, .close = fpga_close,
};

static uint64_t fpga_video_period_ns(struct fpga *f)
{
	uint64_t input = f->regs[0x1010 / 4] * 10ULL;
	uint64_t timer = f->regs[0x103c / 4] * 1000000000ULL / 148500000U;

	if (!(f->regs[0x1004 / 4] & 1) || !input)
		input = 16666666;
	return input > timer ? input : timer;
}

static void fpga_video_tick(struct fpga *f)
{
	uint32_t *r = f->regs, control = r[0x304 / 4];
	unsigned int slot = (r[0x300 / 4] & 7) % 4, count, i, total = 0, expected, bytes = 0;
	uint64_t list, address = 0;
	const unsigned char *raw;

	if (!(r[0x1000 / 4] & 1) || !(control & 1) || !(control & (2U << slot)) ||
	    !(r[0x1004 / 4] & 1) || !f->master)
		return;
	list = r[(0x308 + slot * 12) / 4] | (uint64_t)r[(0x30c + slot * 12) / 4] << 32;
	count = r[(0x310 + slot * 12) / 4];
	/* Each slot's list starts on its own 64 KiB boundary. */
	assert(!(list & 0xffff) && count);
	if (r[0x1000 / 4] & 0x80)
		expected = r[0x40020 / 4] * r[0x60020 / 4] * 3;
	else
		expected = r[0x1008 / 4] * r[0x100c / 4] * 3;
	raw = fpga_translate(f, list, count * 16U);
	for (i = 0; i < count; i++) {
		uint32_t word[4];
		unsigned char *dst;

		memcpy(word, raw + i * 16, sizeof(word));
		address = le32toh(word[0]) | (uint64_t)le32toh(word[1]) << 32;
		bytes = le32toh(word[2]) * 4;
		assert(le32toh(word[3]) == 0x80008000U);
		assert(bytes && bytes <= 4096 && (i + 1 == count || bytes == 4096));
		dst = fpga_translate(f, address, bytes);
		memcpy(dst, f->pattern + ((total + f->frame_no) & 255), bytes);
		if (bytes >= 8) {
			uint32_t header[2] = { htole32(f->frame_no), htole32(i) };

			memcpy(dst, header, sizeof(header));
		}
		total += bytes;
	}
	assert(total == expected);
	if (f->overrun) {
		memset(fpga_translate(f, address + bytes, f->overrun), 0, f->overrun);
		f->overrun = 0;
	}
	f->last_frame_bytes = total;
	f->frame_no++;
	f->frames++;
	r[0x304 / 4] &= ~(2U << slot);
	r[0x300 / 4] = (r[0x300 / 4] & ~7U) | (slot + 1);
	r[0x10 / 4] |= 2;
	if (r[0x1c / 4] & 2)
		fpga_irq(f);
}

static void fpga_audio_tick(struct fpga *f)
{
	uint32_t *r = f->regs;
	unsigned int slot = f->audio_next, i, bytes = r[0x204 / 4] * 4;
	uint64_t address;
	unsigned char *dst;
	int16_t sample;

	if (!(r[8 / 4] & 2) || !f->master)
		return;
	assert(bytes == 1920 && r[0x21c / 4] == 480 && r[0x200 / 4] == 0);
	address = r[(0x208 + 8 * slot) / 4] | (uint64_t)r[(0x20c + 8 * slot) / 4] << 32;
	dst = fpga_translate(f, address, bytes + f->audio_overrun);
	for (i = 0; i < bytes / 2; i++) {
		sample = (int16_t)(f->audio_no * 960 + i + 1);
		memcpy(dst + i * 2, &sample, 2);
	}
	memset(dst + bytes, 0, f->audio_overrun);
	f->audio_overrun = 0;
	f->audio_no++;
	f->audio_periods++;
	f->audio_next ^= 1;
	r[0x14 / 4] = slot + 1;
	r[0x10 / 4] |= 0x20;
	if (r[0x1c / 4] & 0x20)
		fpga_irq(f);
}

static void *fpga_thread(void *opaque)
{
	struct fpga *f = opaque;
	struct timespec nap = { 0, 500000 };
	uint64_t now;

	pthread_mutex_lock(&f->lock);
	while (!f->stop) {
		now = fpga_now();
		if (now >= f->next_video_ns) {
			fpga_video_tick(f);
			f->next_video_ns = now + fpga_video_period_ns(f);
		}
		if (now >= f->next_audio_ns) {
			fpga_audio_tick(f);
			f->next_audio_ns = now + 10000000;
		}
		pthread_mutex_unlock(&f->lock);
		nanosleep(&nap, NULL);
		pthread_mutex_lock(&f->lock);
	}
	pthread_mutex_unlock(&f->lock);
	return NULL;
}

static void fpga_set_input(struct fpga *f, unsigned int width, unsigned int height,
			   unsigned int period)
{
	pthread_mutex_lock(&f->lock);
	f->regs[0x1004 / 4] = 1;
	f->regs[0x1008 / 4] = width;
	f->regs[0x100c / 4] = height;
	f->regs[0x1010 / 4] = period;
	pthread_mutex_unlock(&f->lock);
}

static void fpga_drop_input(struct fpga *f)
{
	pthread_mutex_lock(&f->lock);
	f->regs[0x1004 / 4] = 0;
	f->regs[0x1008 / 4] = 0;
	f->regs[0x100c / 4] = 0;
	f->regs[0x1010 / 4] = 0;
	pthread_mutex_unlock(&f->lock);
}

static uint32_t fpga_reg(struct fpga *f, unsigned int offset)
{
	uint32_t value;

	pthread_mutex_lock(&f->lock);
	value = f->regs[offset / 4];
	pthread_mutex_unlock(&f->lock);
	return value;
}

static void fpga_poke(struct fpga *f, unsigned int offset, uint32_t value)
{
	pthread_mutex_lock(&f->lock);
	f->regs[offset / 4] = value;
	pthread_mutex_unlock(&f->lock);
}

#define FPGA_GET(f, field) ({ \
	__typeof__((f)->field) value_; \
	pthread_mutex_lock(&(f)->lock); \
	value_ = (f)->field; \
	pthread_mutex_unlock(&(f)->lock); \
	value_; })
#define FPGA_SET(f, field, value) do { \
	pthread_mutex_lock(&(f)->lock); \
	(f)->field = (value); \
	pthread_mutex_unlock(&(f)->lock); } while (0)

static unsigned int fpga_live_allocs(struct fpga *f)
{
	unsigned int i, n = 0;

	pthread_mutex_lock(&f->lock);
	for (i = 0; i < FPGA_ALLOCS; i++)
		n += f->allocs[i].live;
	pthread_mutex_unlock(&f->lock);
	return n;
}

/* An idle card after HDMI setup: identity, DDR ready, 1080p60 input. */
static struct fpga *fpga_create(unsigned int bandwidth)
{
	struct fpga *f = calloc(1, sizeof(*f));
	unsigned int i;

	assert(f);
	f->hw.ops = &fpga_ops;
	pthread_mutex_init(&f->lock, NULL);
	f->irq_fd = -1;
	f->bandwidth = bandwidth;
	f->drain = 1;
	f->next_iova = 0x40000000;
	for (i = 0; i < sizeof(f->pattern); i++)
		f->pattern[i] = i & 255;
	f->regs[0] = GC573_FPGA_ID;
	f->regs[0x64 / 4] = GC573_BOARD_REVISION;
	f->regs[0x107c / 4] = 1;
	f->regs[0x103c / 4] = 2475000;
	f->regs[0x1000 / 4] = 0x200;
	f->regs[0x800 / 4] = FPGA_RED_DIVIDER;
	f->regs[0x804 / 4] = FPGA_RED_LED;
	f->regs[0x1004 / 4] = 1;
	f->regs[0x1008 / 4] = 1920;
	f->regs[0x100c / 4] = 1080;
	f->regs[0x1010 / 4] = 1666666;
	assert(!pthread_create(&f->thread, NULL, fpga_thread, f));
	return f;
}

/* Frees whatever the driver retained. */
static void fpga_destroy(struct fpga *f)
{
	unsigned int i;

	FPGA_SET(f, stop, true);
	pthread_join(f->thread, NULL);
	for (i = 0; i < FPGA_ALLOCS; i++)
		if (f->allocs[i].live)
			free(f->allocs[i].cpu);
	if (f->irq_fd >= 0)
		close(f->irq_fd);
	pthread_mutex_destroy(&f->lock);
	free(f);
}
#endif
