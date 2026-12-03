/* SPDX-License-Identifier: GPL-2.0-only */
/* A struct gc573_hw over a plain register array, for tests without a card.
 * Registers read back what was written; untouched ones read as an absent
 * device (0xffffffff) unless a test sets them. No DMA and no interrupts.
 */
#ifndef FAKE_CARD_HW_H
#define FAKE_CARD_HW_H
#include <errno.h>
#include <string.h>
#include <time.h>
#include "gc573d.h"

struct fake_hw {
	struct gc573_hw hw;
	uint32_t regs[GC573_BAR_BYTES / 4];
	uint16_t command;
	const char *name;
	unsigned int reads, writes;
	/* Delay before returning a block status read, to stretch the gap
	 * between READ START and its first sample.
	 */
	unsigned int status_delay_us;
	unsigned int last_write_offset, last_write_value;
};

static inline struct fake_hw *fake_of(struct gc573_hw *hw)
{
	return (struct fake_hw *)hw;
}

static inline uint32_t fake_read32(struct gc573_hw *hw, unsigned int offset)
{
	struct fake_hw *f = fake_of(hw);

	__atomic_add_fetch(&f->reads, 1, __ATOMIC_RELAXED);
	if (offset == GC573_BLOCK_STATUS && f->status_delay_us) {
		struct timespec delay = { 0, (long)f->status_delay_us * 1000L };

		nanosleep(&delay, NULL);
	}
	return __atomic_load_n(&f->regs[offset / 4], __ATOMIC_RELAXED);
}

static inline void fake_write32(struct gc573_hw *hw, unsigned int offset, uint32_t value)
{
	struct fake_hw *f = fake_of(hw);

	__atomic_add_fetch(&f->writes, 1, __ATOMIC_RELAXED);
	f->last_write_offset = offset;
	f->last_write_value = value;
	__atomic_store_n(&f->regs[offset / 4], value, __ATOMIC_RELAXED);
}

static inline uint8_t fake_read8(struct gc573_hw *hw, unsigned int offset)
{
	return fake_read32(hw, offset & ~3U) >> ((offset & 3) * 8);
}

static inline void fake_write8(struct gc573_hw *hw, unsigned int offset, uint8_t value)
{
	struct fake_hw *f = fake_of(hw);
	uint32_t word = f->regs[offset / 4];
	unsigned int shift = (offset & 3) * 8;

	fake_write32(hw, offset & ~3U, (word & ~(0xffU << shift)) | ((uint32_t)value << shift));
}

static inline int fake_irq_enable(struct gc573_hw *hw) { (void)hw; return -ENOSYS; }
static inline void fake_irq_disable(struct gc573_hw *hw) { (void)hw; }
static inline int fake_set_master(struct gc573_hw *hw, bool enable)
{ (void)hw; (void)enable; return 0; }
static inline int fake_wait_pending(struct gc573_hw *hw) { (void)hw; return 1; }
static inline unsigned int fake_bandwidth(struct gc573_hw *hw) { (void)hw; return 16000; }
static inline uint16_t fake_initial_command(struct gc573_hw *hw) { return fake_of(hw)->command; }
static inline int fake_dma_alloc(struct gc573_hw *hw, size_t bytes, struct gc573_dma *out)
{ (void)hw; (void)bytes; (void)out; return -ENOMEM; }
static inline void fake_dma_free(struct gc573_hw *hw, struct gc573_dma *dma) { (void)hw; (void)dma; }
static inline const char *fake_name(struct gc573_hw *hw)
{ return fake_of(hw)->name ? fake_of(hw)->name : "0000:05:00.0"; }
static inline void fake_close(struct gc573_hw *hw) { (void)hw; }

static const struct gc573_hw_ops fake_hw_ops = {
	.read32 = fake_read32, .write32 = fake_write32,
	.read8 = fake_read8, .write8 = fake_write8,
	.irq_enable = fake_irq_enable, .irq_disable = fake_irq_disable,
	.set_master = fake_set_master, .wait_pending = fake_wait_pending,
	.bandwidth_mbps = fake_bandwidth, .initial_command = fake_initial_command,
	.dma_alloc = fake_dma_alloc, .dma_free = fake_dma_free,
	.name = fake_name, .close = fake_close,
};

/* An absent card: every register reads 0xffffffff. */
static inline void fake_init(struct fake_hw *f)
{
	memset(f, 0, sizeof(*f));
	f->hw.ops = &fake_hw_ops;
	memset(f->regs, 0xff, sizeof(f->regs));
}
#endif
