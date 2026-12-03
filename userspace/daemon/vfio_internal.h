/* SPDX-License-Identifier: GPL-2.0-only */
/* Pure helpers of vfio.c, exposed so tests can run them against a fake
 * sysfs/dev tree. Production code passes "/sys" and "/dev".
 */
#ifndef GC573_VFIO_INTERNAL_H
#define GC573_VFIO_INTERNAL_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

/* IOVAs handed to the card stay in [FLOOR, LIMIT). The fallback window is
 * used when the IOMMU does not report its usable ranges.
 */
#define GC573_IOVA_FLOOR 0x10000000ULL
#define GC573_IOVA_LIMIT 0x100000000ULL
#define GC573_IOVA_FALLBACK_END 0xe0000000ULL

struct gc573_iova_range {
	uint64_t start, end; /* [start, end) */
};

/* First-fit allocator over a sorted list of free ranges. */
struct gc573_iova {
	struct gc573_iova_range *free;
	size_t count, capacity;
	uint64_t page;
};

/* USABLE lists what the IOMMU can translate (NULL/0 for the fallback
 * window); it is clipped to [GC573_IOVA_FLOOR, GC573_IOVA_LIMIT) and to
 * PAGE boundaries. Returns 0, -ENOSPC when nothing usable remains, or
 * -ENOMEM.
 */
int gc573_iova_init(struct gc573_iova *iova, const struct gc573_iova_range *usable,
		    size_t count, uint64_t page);
/* BYTES is rounded up to a page; the result is aligned to that size rounded
 * up to a power of two. Returns 0, -ENOSPC or -ENOMEM.
 */
int gc573_iova_alloc(struct gc573_iova *iova, uint64_t bytes, uint64_t *out);
/* Return a range from gc573_iova_alloc() with the same BYTES. */
void gc573_iova_free(struct gc573_iova *iova, uint64_t start, uint64_t bytes);
void gc573_iova_destroy(struct gc573_iova *iova);

/* Mb/s per lane after encoding overhead for a sysfs current_link_speed
 * string such as "5.0 GT/s PCIe"; 0 for "Unknown" or anything unparsable.
 */
unsigned int gc573_pcie_speed_mbps(const char *text);
/* pcie_bandwidth_available() from sysfs: BDF and every PCI parent. */
unsigned int gc573_bandwidth_at(const char *sysfs, const char *bdf);
/* Offset of the PCI Express capability in the first SIZE bytes of config
 * space, or 0 when there is none.
 */
unsigned int gc573_pcie_capability(const uint8_t *config, size_t size);

int gc573_find_card_at(const char *sysfs, char *bdf, size_t bdf_size,
		       char *message, size_t message_size);
/* The sysfs part of opening: identity, vfio-pci binding and IOMMU group.
 * Stores the group number in *GROUP. Returns 0 or -errno with MESSAGE set.
 */
int gc573_vfio_locate(const char *sysfs, const char *bdf, int *group,
		      char *message, size_t message_size);
int gc573_vfio_check_at(const char *sysfs, const char *dev, FILE *out);

#endif
