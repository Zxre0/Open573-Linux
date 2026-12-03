// SPDX-License-Identifier: GPL-2.0-only
/* struct gc573_hw for the real card, reached through vfio-pci with the
 * VFIO group/container API and a type1 IOMMU.
 */
#include <dirent.h>
#include <endian.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/capability.h>
#include <linux/pci_regs.h>
#include <linux/vfio.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <syslog.h>
#include <time.h>
#include <unistd.h>
#include "gc573d.h"
#include "vfio_internal.h"

#define GC573_VENDOR 0x1461
#define GC573_DEVICE 0x0054
#define GC573_SUBSYSTEM_DEVICE 0x5730
#define GC573_PINNED_BYTES (64ULL << 20) /* engine needs ~46 MiB */
#define GC573_MAX_AREAS 8

static const char install_hint[] = "run ./install.sh --userspace to bind it to vfio-pci";

/* ---- Small sysfs helpers ----------------------------------------------- */

static void say(char *message, size_t size, const char *format, ...)
	__attribute__((format(printf, 3, 4)));
static void say(char *message, size_t size, const char *format, ...)
{
	va_list args;

	if (!message || !size)
		return;
	va_start(args, format);
	vsnprintf(message, size, format, args);
	va_end(args);
}

/* Contents of a sysfs attribute without the trailing newline. */
static int read_text(const char *path, char *buf, size_t size)
{
	ssize_t n;
	int fd = open(path, O_RDONLY | O_CLOEXEC);

	if (fd < 0)
		return -errno;
	n = read(fd, buf, size - 1);
	if (n < 0) {
		n = -errno;
		close(fd);
		return (int)n;
	}
	close(fd);
	buf[n] = 0;
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == ' '))
		buf[--n] = 0;
	return 0;
}

static int read_hex(const char *dir, const char *name, unsigned long *value)
{
	char path[PATH_MAX], text[32], *end;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	if (read_text(path, text, sizeof(text)))
		return -ENOENT;
	errno = 0;
	*value = strtoul(text, &end, 0);
	return errno || end == text ? -EINVAL : 0;
}

/* Bounded copy of a path component; truncation is acceptable here. */
static void copy_name(char *out, size_t size, const char *name)
{
	size_t n = strnlen(name, size - 1);

	memcpy(out, name, n);
	out[n] = 0;
}

/* Last component of symlink DIR/NAME, or an empty string when absent. */
static void link_name(const char *dir, const char *name, char *out, size_t size)
{
	char path[PATH_MAX], target[PATH_MAX];
	const char *slash;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	n = readlink(path, target, sizeof(target) - 1);
	if (n <= 0) {
		out[0] = 0;
		return;
	}
	target[n] = 0;
	slash = strrchr(target, '/');
	copy_name(out, size, slash ? slash + 1 : target);
}

static bool is_bdf(const char *name)
{
	unsigned int domain, bus, slot, function;
	int used = -1;

	if (sscanf(name, "%x:%2x:%2x.%1x%n", &domain, &bus, &slot, &function, &used) != 4)
		return false;
	return used == (int)strlen(name);
}

/* Drivers that VFIO accepts on the other members of an IOMMU group. */
static bool driver_shareable(const char *driver)
{
	return !driver[0] || !strcmp(driver, "vfio-pci") ||
	       !strcmp(driver, "pcieport") || !strcmp(driver, "pci-stub");
}

/* The first device of GROUP other than SELF whose driver keeps the group
 * from being viable. Returns true with WHO/DRIVER filled in.
 */
static bool group_blocker(const char *sysfs, int group, const char *self,
			  char *who, size_t who_size, char *driver, size_t driver_size)
{
	char path[PATH_MAX], dev[PATH_MAX + NAME_MAX + 2];
	struct dirent *entry;
	bool found = false;
	DIR *dir;

	snprintf(path, sizeof(path), "%s/kernel/iommu_groups/%d/devices", sysfs, group);
	dir = opendir(path);
	if (!dir)
		return false;
	while (!found && (entry = readdir(dir))) {
		if (entry->d_name[0] == '.' || !strcmp(entry->d_name, self))
			continue;
		snprintf(dev, sizeof(dev), "%s/%s", path, entry->d_name);
		link_name(dev, "driver", driver, driver_size);
		if (!driver_shareable(driver)) {
			copy_name(who, who_size, entry->d_name);
			found = true;
		}
	}
	closedir(dir);
	return found;
}

/* ---- Card discovery ---------------------------------------------------- */

int gc573_find_card_at(const char *sysfs, char *bdf, size_t bdf_size,
		       char *message, size_t message_size)
{
	char path[PATH_MAX], first[64] = "", second[64] = "", odd[64] = "";
	unsigned long vendor, device, sub_vendor = 0, sub_device = 0, odd_sub = 0;
	struct dirent *entry;
	unsigned int found = 0;
	DIR *dir;

	snprintf(path, sizeof(path), "%s/bus/pci/devices", sysfs);
	dir = opendir(path);
	if (!dir) {
		say(message, message_size, "Cannot list PCI devices in %s: %s",
		    path, strerror(errno));
		return -ENOENT;
	}
	while ((entry = readdir(dir))) {
		char dev[PATH_MAX + NAME_MAX + 2];

		if (entry->d_name[0] == '.')
			continue;
		snprintf(dev, sizeof(dev), "%s/%s", path, entry->d_name);
		if (read_hex(dev, "vendor", &vendor) || read_hex(dev, "device", &device) ||
		    vendor != GC573_VENDOR || device != GC573_DEVICE)
			continue;
		if (read_hex(dev, "subsystem_vendor", &sub_vendor) ||
		    read_hex(dev, "subsystem_device", &sub_device) ||
		    sub_vendor != GC573_VENDOR || sub_device != GC573_SUBSYSTEM_DEVICE) {
			copy_name(odd, sizeof(odd), entry->d_name);
			odd_sub = sub_vendor << 16 | sub_device;
			continue;
		}
		if (!found++)
			copy_name(first, sizeof(first), entry->d_name);
		else if (found == 2)
			copy_name(second, sizeof(second), entry->d_name);
	}
	closedir(dir);
	if (!found) {
		if (odd[0])
			say(message, message_size,
			    "No supported AVerMedia GC573 found; %s is a 1461:0054 device with subsystem %04lx:%04lx, which this driver does not support",
			    odd, odd_sub >> 16, odd_sub & 0xffff);
		else
			say(message, message_size,
			    "No AVerMedia GC573 (PCI 1461:0054, subsystem 1461:5730) found; check that the card is seated and visible in lspci");
		return -ENODEV;
	}
	if (found > 1) {
		say(message, message_size,
		    "Found %u AVerMedia GC573 cards (%s, %s%s); only a single card is supported",
		    found, first, second, found > 2 ? ", ..." : "");
		return -ENOTUNIQ;
	}
	if (strlen(first) >= bdf_size) {
		say(message, message_size, "PCI address %s does not fit", first);
		return -ENAMETOOLONG;
	}
	snprintf(bdf, bdf_size, "%s", first);
	return 0;
}

int gc573_find_card(char *bdf, size_t bdf_size, char *message, size_t message_size)
{
	return gc573_find_card_at("/sys", bdf, bdf_size, message, message_size);
}

int gc573_vfio_locate(const char *sysfs, const char *bdf, int *group,
		      char *message, size_t message_size)
{
	char dev[PATH_MAX], driver[64], name[64], who[64], *end;
	unsigned long vendor, device, sub_vendor, sub_device;
	long number;

	snprintf(dev, sizeof(dev), "%s/bus/pci/devices/%s", sysfs, bdf);
	if (read_hex(dev, "vendor", &vendor) || read_hex(dev, "device", &device)) {
		say(message, message_size, "PCI device %s does not exist", bdf);
		return -ENODEV;
	}
	if (read_hex(dev, "subsystem_vendor", &sub_vendor) ||
	    read_hex(dev, "subsystem_device", &sub_device) ||
	    vendor != GC573_VENDOR || device != GC573_DEVICE ||
	    sub_vendor != GC573_VENDOR || sub_device != GC573_SUBSYSTEM_DEVICE) {
		say(message, message_size, "PCI device %s is not an AVerMedia GC573", bdf);
		return -ENODEV;
	}
	link_name(dev, "driver", driver, sizeof(driver));
	if (!driver[0]) {
		say(message, message_size, "The GC573 at %s is not bound to vfio-pci; %s",
		    bdf, install_hint);
		return -ENODEV;
	}
	if (strcmp(driver, "vfio-pci")) {
		say(message, message_size,
		    "The GC573 at %s is bound to %s instead of vfio-pci; %s",
		    bdf, driver, install_hint);
		return -EBUSY;
	}
	link_name(dev, "iommu_group", name, sizeof(name));
	if (!name[0]) {
		say(message, message_size,
		    "The GC573 at %s has no IOMMU group, so the IOMMU is off; enable VT-d or AMD-Vi in the firmware setup; on Intel also boot with intel_iommu=on, on AMD make sure amd_iommu=off is not set",
		    bdf);
		return -ENODEV;
	}
	number = strtol(name, &end, 10);
	if (*end || number < 0 || number > INT_MAX) {
		say(message, message_size, "Unexpected IOMMU group name \"%s\" for %s", name, bdf);
		return -EINVAL;
	}
	*group = (int)number;
	if (group_blocker(sysfs, *group, bdf, who, sizeof(who), driver, sizeof(driver))) {
		say(message, message_size,
		    "IOMMU group %d of the GC573 also contains %s, which is bound to %s; VFIO needs every device in the group unbound or bound to vfio-pci, pcieport or pci-stub",
		    *group, who, driver);
		return -EBUSY;
	}
	return 0;
}

/* ---- Link bandwidth ---------------------------------------------------- */

unsigned int gc573_pcie_speed_mbps(const char *text)
{
	/* PCIE_SPEED2MBS_ENC(): 8b/10b up to 5 GT/s, 128b/130b to 32 GT/s,
	 * and 64 GT/s counted without overhead as the kernel does.
	 */
	static const struct {
		unsigned int tenths, mbps;
	} speeds[] = {
		{ 25, 2000 }, { 50, 4000 }, { 80, 7876 }, { 160, 15753 },
		{ 320, 31507 }, { 640, 64000 },
	};
	unsigned int whole, fraction = 0, i;
	int used = 0;

	if (sscanf(text, "%u%n", &whole, &used) != 1)
		return 0;
	text += used;
	if (*text == '.') {
		if (text[1] < '0' || text[1] > '9')
			return 0;
		fraction = (unsigned int)(text[1] - '0');
		text += 2;
	}
	if (strncmp(text, " GT/s", 5))
		return 0;
	for (i = 0; i < sizeof(speeds) / sizeof(speeds[0]); i++)
		if (speeds[i].tenths == whole * 10 + fraction)
			return speeds[i].mbps;
	return 0;
}

unsigned int gc573_bandwidth_at(const char *sysfs, const char *bdf)
{
	char path[PATH_MAX], resolved[PATH_MAX], file[PATH_MAX + 32], text[64];
	unsigned int bw = 0;

	snprintf(path, sizeof(path), "%s/bus/pci/devices/%s", sysfs, bdf);
	if (!realpath(path, resolved))
		return 0;
	for (;;) {
		char *slash = strrchr(resolved, '/');
		unsigned int speed = 0, width = 0, next;

		if (!slash || !is_bdf(slash + 1))
			break;
		snprintf(file, sizeof(file), "%s/current_link_speed", resolved);
		if (!read_text(file, text, sizeof(text)))
			speed = gc573_pcie_speed_mbps(text);
		snprintf(file, sizeof(file), "%s/current_link_width", resolved);
		if (!read_text(file, text, sizeof(text)) && sscanf(text, "%u", &width) != 1)
			width = 0;
		next = speed * width;
		/* The kernel's comparison: a zero link is taken, and the next
		 * hop then replaces it.
		 */
		if (!bw || next <= bw)
			bw = next;
		*slash = 0;
	}
	return bw;
}

/* ---- Config space -------------------------------------------------------- */

unsigned int gc573_pcie_capability(const uint8_t *config, size_t size)
{
	unsigned int pos, guard;

	if (size < PCI_CAPABILITY_LIST + 1 ||
	    !((config[PCI_STATUS] | config[PCI_STATUS + 1] << 8) & PCI_STATUS_CAP_LIST))
		return 0;
	pos = config[PCI_CAPABILITY_LIST] & ~3U;
	/* 48 capabilities fill the space after the header; stop loops. */
	for (guard = 0; guard < 48 && pos >= 0x40 && pos + 1 < size; guard++) {
		if (config[pos] == 0xff)
			return 0;
		if (config[pos] == PCI_CAP_ID_EXP)
			return pos;
		pos = config[pos + 1] & ~3U;
	}
	return 0;
}

/* ---- IOVA allocator -------------------------------------------------------- */

static int iova_insert(struct gc573_iova *iova, size_t at, uint64_t start, uint64_t end)
{
	if (iova->count == iova->capacity) {
		size_t capacity = iova->capacity ? iova->capacity * 2 : 8;
		void *grown = realloc(iova->free, capacity * sizeof(*iova->free));

		if (!grown)
			return -ENOMEM;
		iova->free = grown;
		iova->capacity = capacity;
	}
	memmove(&iova->free[at + 1], &iova->free[at],
		(iova->count - at) * sizeof(*iova->free));
	iova->free[at] = (struct gc573_iova_range){ start, end };
	iova->count++;
	return 0;
}

static void iova_remove(struct gc573_iova *iova, size_t at)
{
	memmove(&iova->free[at], &iova->free[at + 1],
		(iova->count - at - 1) * sizeof(*iova->free));
	iova->count--;
}

int gc573_iova_init(struct gc573_iova *iova, const struct gc573_iova_range *usable,
		    size_t count, uint64_t page)
{
	static const struct gc573_iova_range fallback = {
		GC573_IOVA_FLOOR, GC573_IOVA_FALLBACK_END,
	};
	size_t i;

	*iova = (struct gc573_iova){ .page = page };
	if (!usable || !count) {
		usable = &fallback;
		count = 1;
	}
	for (i = 0; i < count; i++) {
		uint64_t start = usable[i].start, end = usable[i].end;
		size_t at = 0;

		if (start < GC573_IOVA_FLOOR)
			start = GC573_IOVA_FLOOR;
		if (end > GC573_IOVA_LIMIT)
			end = GC573_IOVA_LIMIT;
		start = (start + page - 1) & ~(page - 1);
		end &= ~(page - 1);
		if (start >= end)
			continue;
		while (at < iova->count && iova->free[at].start < start)
			at++;
		if (iova_insert(iova, at, start, end)) {
			gc573_iova_destroy(iova);
			return -ENOMEM;
		}
	}
	return iova->count ? 0 : -ENOSPC;
}

int gc573_iova_alloc(struct gc573_iova *iova, uint64_t bytes, uint64_t *out)
{
	uint64_t size, align = 1;
	size_t i;

	if (!bytes || bytes > GC573_IOVA_LIMIT)
		return -ENOSPC;
	size = (bytes + iova->page - 1) & ~(iova->page - 1);
	while (align < size)
		align <<= 1;
	for (i = 0; i < iova->count; i++) {
		struct gc573_iova_range r = iova->free[i];
		uint64_t at = (r.start + align - 1) & ~(align - 1);

		if (at < r.start || at > r.end || r.end - at < size)
			continue;
		/* Keep the tail first so that the head can reuse slot I. */
		if (at + size < r.end) {
			if (iova_insert(iova, i + 1, at + size, r.end))
				return -ENOMEM;
		}
		if (at > r.start)
			iova->free[i].end = at;
		else
			iova_remove(iova, i);
		*out = at;
		return 0;
	}
	return -ENOSPC;
}

void gc573_iova_free(struct gc573_iova *iova, uint64_t start, uint64_t bytes)
{
	uint64_t end = start + ((bytes + iova->page - 1) & ~(iova->page - 1));
	size_t at = 0;

	while (at < iova->count && iova->free[at].start < start)
		at++;
	if (at > 0 && iova->free[at - 1].end == start) {
		iova->free[at - 1].end = end;
		if (at < iova->count && iova->free[at].start == end) {
			iova->free[at - 1].end = iova->free[at].end;
			iova_remove(iova, at);
		}
		return;
	}
	if (at < iova->count && iova->free[at].start == end) {
		iova->free[at].start = start;
		return;
	}
	/* Out of memory here only loses the range for this process's life. */
	iova_insert(iova, at, start, end);
}

void gc573_iova_destroy(struct gc573_iova *iova)
{
	free(iova->free);
	*iova = (struct gc573_iova){ .page = iova->page };
}

/* ---- The open device ---------------------------------------------------- */

struct vfio_mapping {
	struct vfio_mapping *next;
	void *cpu;
	uint64_t iova;
	size_t bytes; /* rounded to the IOMMU page */
};

struct gc573_vfio {
	struct gc573_hw hw;
	char bdf[64];
	int container, group, device;
	int irq_fd, irq_index;
	uint64_t config_offset, bar_offset;
	/* BAR0 is mapped whole unless VFIO reports sparse mmap areas; the
	 * holes are then reached with pread/pwrite on the device fd.
	 */
	uint8_t *bar;
	bool bar_whole;
	unsigned int area_count;
	struct { uint64_t offset, size; } areas[GC573_MAX_AREAS];
	uint16_t initial_command;
	bool command_owned; /* bus mastering was clear when we took over */
	unsigned int pcie_cap;
	pthread_mutex_t config_lock;
	pthread_mutex_t dma_lock;
	struct gc573_iova iova;
	struct vfio_mapping *mappings;
};

static struct gc573_vfio *to_vfio(struct gc573_hw *hw)
{
	return (struct gc573_vfio *)hw;
}

static bool bar_direct(struct gc573_vfio *v, unsigned int offset, unsigned int width)
{
	unsigned int i;

	if (v->bar_whole)
		return true;
	for (i = 0; i < v->area_count; i++)
		if (offset >= v->areas[i].offset &&
		    offset + width <= v->areas[i].offset + v->areas[i].size)
			return true;
	return false;
}

static uint32_t vfio_read32(struct gc573_hw *hw, unsigned int offset)
{
	struct gc573_vfio *v = to_vfio(hw);
	uint32_t value;

	/* Like a master abort, so a bad offset never faults the daemon. */
	if (offset > GC573_BAR_BYTES - 4 || (offset & 3))
		return ~0U;
	if (bar_direct(v, offset, 4))
		return le32toh(*(volatile uint32_t *)(v->bar + offset));
	if (pread(v->device, &value, 4, (off_t)(v->bar_offset + offset)) != 4)
		return ~0U;
	return le32toh(value);
}

static void vfio_write32(struct gc573_hw *hw, unsigned int offset, uint32_t value)
{
	struct gc573_vfio *v = to_vfio(hw);

	if (offset > GC573_BAR_BYTES - 4 || (offset & 3))
		return;
	value = htole32(value);
	if (bar_direct(v, offset, 4))
		*(volatile uint32_t *)(v->bar + offset) = value;
	else if (pwrite(v->device, &value, 4, (off_t)(v->bar_offset + offset)) != 4)
		gc573_log(LOG_WARNING, "BAR0 write at %#x failed", offset);
}

static uint8_t vfio_read8(struct gc573_hw *hw, unsigned int offset)
{
	struct gc573_vfio *v = to_vfio(hw);
	uint8_t value;

	if (offset >= GC573_BAR_BYTES)
		return 0xff;
	if (bar_direct(v, offset, 1))
		return *(volatile uint8_t *)(v->bar + offset);
	if (pread(v->device, &value, 1, (off_t)(v->bar_offset + offset)) != 1)
		return 0xff;
	return value;
}

static void vfio_write8(struct gc573_hw *hw, unsigned int offset, uint8_t value)
{
	struct gc573_vfio *v = to_vfio(hw);

	if (offset >= GC573_BAR_BYTES)
		return;
	if (bar_direct(v, offset, 1))
		*(volatile uint8_t *)(v->bar + offset) = value;
	else if (pwrite(v->device, &value, 1, (off_t)(v->bar_offset + offset)) != 1)
		gc573_log(LOG_WARNING, "BAR0 byte write at %#x failed", offset);
}

static int config_read16(struct gc573_vfio *v, unsigned int where, uint16_t *value)
{
	uint16_t raw;

	if (pread(v->device, &raw, 2, (off_t)(v->config_offset + where)) != 2)
		return -EIO;
	*value = le16toh(raw);
	return 0;
}

static int config_write16(struct gc573_vfio *v, unsigned int where, uint16_t value)
{
	uint16_t raw = htole16(value);

	return pwrite(v->device, &raw, 2, (off_t)(v->config_offset + where)) == 2 ? 0 : -EIO;
}

static int command_update(struct gc573_vfio *v, uint16_t set, uint16_t clear)
{
	uint16_t command;
	int ret;

	pthread_mutex_lock(&v->config_lock);
	ret = config_read16(v, PCI_COMMAND, &command);
	if (!ret && (command & clear || (command & set) != set))
		ret = config_write16(v, PCI_COMMAND, (uint16_t)((command & ~clear) | set));
	pthread_mutex_unlock(&v->config_lock);
	return ret;
}

static int vfio_set_master(struct gc573_hw *hw, bool enable)
{
	struct gc573_vfio *v = to_vfio(hw);

	return enable ? command_update(v, PCI_COMMAND_MASTER, 0) :
			command_update(v, 0, PCI_COMMAND_MASTER);
}

static void sleep_ms(unsigned int ms)
{
	struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };

	while (nanosleep(&t, &t) && errno == EINTR)
		;
}

static int vfio_wait_pending(struct gc573_hw *hw)
{
	struct gc573_vfio *v = to_vfio(hw);
	unsigned int i;

	/* As pci_wait_for_pending_transaction(): nothing to wait for
	 * without a PCI Express capability.
	 */
	if (!v->pcie_cap)
		return 1;
	for (i = 0; i < 4; i++) {
		uint16_t status;

		if (i)
			sleep_ms((1U << (i - 1)) * 100);
		if (config_read16(v, v->pcie_cap + PCI_EXP_DEVSTA, &status))
			continue;
		if (!(status & PCI_EXP_DEVSTA_TRPND))
			return 1;
	}
	return 0;
}

static unsigned int vfio_bandwidth_mbps(struct gc573_hw *hw)
{
	return gc573_bandwidth_at("/sys", to_vfio(hw)->bdf);
}

static uint16_t vfio_initial_command(struct gc573_hw *hw)
{
	return to_vfio(hw)->initial_command;
}

static int irq_count(struct gc573_vfio *v, unsigned int index)
{
	struct vfio_irq_info info = { .argsz = sizeof(info), .index = index };

	if (ioctl(v->device, VFIO_DEVICE_GET_IRQ_INFO, &info) ||
	    !(info.flags & VFIO_IRQ_INFO_EVENTFD))
		return 0;
	return (int)info.count;
}

static int irq_set(struct gc573_vfio *v, unsigned int index, int fd)
{
	char buf[sizeof(struct vfio_irq_set) + sizeof(int32_t)];
	struct vfio_irq_set *set = (struct vfio_irq_set *)buf;
	int32_t value = fd;

	memset(buf, 0, sizeof(buf));
	set->argsz = sizeof(buf);
	set->index = index;
	set->start = 0;
	if (fd >= 0) {
		set->flags = VFIO_IRQ_SET_DATA_EVENTFD | VFIO_IRQ_SET_ACTION_TRIGGER;
		set->count = 1;
		memcpy(set->data, &value, sizeof(value));
	} else {
		set->argsz = sizeof(*set);
		set->flags = VFIO_IRQ_SET_DATA_NONE | VFIO_IRQ_SET_ACTION_TRIGGER;
		set->count = 0;
	}
	return ioctl(v->device, VFIO_DEVICE_SET_IRQS, set) ? -errno : 0;
}

static int vfio_irq_enable(struct gc573_hw *hw)
{
	struct gc573_vfio *v = to_vfio(hw);
	unsigned int index;
	int fd, ret;

	if (v->irq_fd >= 0)
		return v->irq_fd;
	/* One vector is all the card uses: MSI-X when offered, else MSI. */
	if (irq_count(v, VFIO_PCI_MSIX_IRQ_INDEX) >= 1)
		index = VFIO_PCI_MSIX_IRQ_INDEX;
	else if (irq_count(v, VFIO_PCI_MSI_IRQ_INDEX) >= 1)
		index = VFIO_PCI_MSI_IRQ_INDEX;
	else
		return -ENOTSUP;
	fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
	if (fd < 0)
		return -errno;
	ret = irq_set(v, index, fd);
	if (ret) {
		close(fd);
		return ret;
	}
	v->irq_fd = fd;
	v->irq_index = (int)index;
	return fd;
}

static void vfio_irq_disable(struct gc573_hw *hw)
{
	struct gc573_vfio *v = to_vfio(hw);

	if (v->irq_fd < 0)
		return;
	if (irq_set(v, (unsigned int)v->irq_index, -1))
		gc573_log(LOG_WARNING, "Disabling the interrupt of %s failed", v->bdf);
	close(v->irq_fd);
	v->irq_fd = -1;
}

static int vfio_dma_alloc(struct gc573_hw *hw, size_t bytes, struct gc573_dma *out)
{
	struct gc573_vfio *v = to_vfio(hw);
	struct vfio_iommu_type1_dma_map map = {
		.argsz = sizeof(map),
		.flags = VFIO_DMA_MAP_FLAG_READ | VFIO_DMA_MAP_FLAG_WRITE,
	};
	struct vfio_mapping *m;
	uint64_t iova;
	size_t size;
	void *cpu;
	int ret;

	if (!bytes)
		return -EINVAL;
	size = (bytes + v->iova.page - 1) & ~(size_t)(v->iova.page - 1);
	m = calloc(1, sizeof(*m));
	if (!m)
		return -ENOMEM;
	cpu = mmap(NULL, size, PROT_READ | PROT_WRITE,
		   MAP_PRIVATE | MAP_ANONYMOUS | MAP_POPULATE, -1, 0);
	if (cpu == MAP_FAILED) {
		free(m);
		return -ENOMEM;
	}
	/* A fork must not copy-on-write pages the device writes into. */
	madvise(cpu, size, MADV_DONTFORK);
	pthread_mutex_lock(&v->dma_lock);
	ret = gc573_iova_alloc(&v->iova, size, &iova);
	if (ret) {
		pthread_mutex_unlock(&v->dma_lock);
		gc573_log(LOG_ERR, "No IOVA space left for a %zu byte DMA buffer", size);
		goto unmap;
	}
	map.vaddr = (uintptr_t)cpu;
	map.iova = iova;
	map.size = size;
	if (ioctl(v->container, VFIO_IOMMU_MAP_DMA, &map)) {
		ret = -errno;
		gc573_iova_free(&v->iova, iova, size);
		pthread_mutex_unlock(&v->dma_lock);
		if (ret == -ENOMEM)
			gc573_log(LOG_ERR,
				  "Pinning %zu bytes of DMA memory failed: the locked-memory limit (RLIMIT_MEMLOCK) is too low; the installed gc573d.service raises it (LimitMEMLOCK), or start gc573d with a memlock limit of at least 64 MiB",
				  size);
		else
			gc573_log(LOG_ERR, "VFIO_IOMMU_MAP_DMA of %zu bytes failed: %s",
				  size, strerror(-ret));
		goto unmap;
	}
	m->cpu = cpu;
	m->iova = iova;
	m->bytes = size;
	m->next = v->mappings;
	v->mappings = m;
	pthread_mutex_unlock(&v->dma_lock);
	*out = (struct gc573_dma){ .cpu = cpu, .iova = iova, .bytes = bytes };
	return 0;
unmap:
	munmap(cpu, size);
	free(m);
	return ret;
}

/* Called with dma_lock held; frees M. */
static void mapping_release(struct gc573_vfio *v, struct vfio_mapping *m)
{
	struct vfio_iommu_type1_dma_unmap unmap = {
		.argsz = sizeof(unmap), .iova = m->iova, .size = m->bytes,
	};

	if (ioctl(v->container, VFIO_IOMMU_UNMAP_DMA, &unmap) || unmap.size != m->bytes)
		/* The device may still reach the range: never hand it out again. */
		gc573_log(LOG_WARNING, "Unmapping IOVA %#llx failed; the range stays reserved",
			  (unsigned long long)m->iova);
	else
		gc573_iova_free(&v->iova, m->iova, m->bytes);
	munmap(m->cpu, m->bytes);
	free(m);
}

static void vfio_dma_free(struct gc573_hw *hw, struct gc573_dma *dma)
{
	struct gc573_vfio *v = to_vfio(hw);
	struct vfio_mapping **link, *m;

	if (!dma->cpu)
		return;
	pthread_mutex_lock(&v->dma_lock);
	for (link = &v->mappings; (m = *link); link = &m->next) {
		if (m->cpu == dma->cpu) {
			*link = m->next;
			mapping_release(v, m);
			break;
		}
	}
	pthread_mutex_unlock(&v->dma_lock);
	*dma = (struct gc573_dma){ 0 };
}

static const char *vfio_name(struct gc573_hw *hw)
{
	return to_vfio(hw)->bdf;
}

static void vfio_destroy(struct gc573_vfio *v)
{
	if (v->device >= 0) {
		vfio_irq_disable(&v->hw);
		if (v->command_owned)
			vfio_set_master(&v->hw, false);
	}
	pthread_mutex_lock(&v->dma_lock);
	while (v->mappings) {
		struct vfio_mapping *m = v->mappings;

		v->mappings = m->next;
		mapping_release(v, m);
	}
	pthread_mutex_unlock(&v->dma_lock);
	gc573_iova_destroy(&v->iova);
	if (v->bar)
		munmap(v->bar, GC573_BAR_BYTES);
	/* vfio-pci may reset the function when the last device fd closes. */
	if (v->device >= 0)
		close(v->device);
	if (v->group >= 0)
		close(v->group);
	if (v->container >= 0)
		close(v->container);
	pthread_mutex_destroy(&v->config_lock);
	pthread_mutex_destroy(&v->dma_lock);
	free(v);
}

static void vfio_close(struct gc573_hw *hw)
{
	if (hw)
		vfio_destroy(to_vfio(hw));
}

static const struct gc573_hw_ops vfio_ops = {
	.read32 = vfio_read32,
	.write32 = vfio_write32,
	.read8 = vfio_read8,
	.write8 = vfio_write8,
	.irq_enable = vfio_irq_enable,
	.irq_disable = vfio_irq_disable,
	.set_master = vfio_set_master,
	.wait_pending = vfio_wait_pending,
	.bandwidth_mbps = vfio_bandwidth_mbps,
	.initial_command = vfio_initial_command,
	.dma_alloc = vfio_dma_alloc,
	.dma_free = vfio_dma_free,
	.name = vfio_name,
	.close = vfio_close,
};

/* ---- Opening ------------------------------------------------------------- */

/* Usable IOVA ranges from the type1 IOMMU, plus its smallest page size.
 * Returns the number of ranges stored in *RANGES (malloc'd; may be 0).
 */
static size_t iommu_ranges(int container, struct gc573_iova_range **ranges,
			   uint64_t *min_page)
{
	struct vfio_iommu_type1_info *info;
	struct vfio_info_cap_header *cap;
	size_t count = 0;
	uint32_t next;

	*ranges = NULL;
	info = calloc(1, sizeof(*info));
	if (!info)
		return 0;
	info->argsz = sizeof(*info);
	if (ioctl(container, VFIO_IOMMU_GET_INFO, info))
		goto out;
	if (info->flags & VFIO_IOMMU_INFO_PGSIZES && info->iova_pgsizes)
		*min_page = info->iova_pgsizes & -info->iova_pgsizes;
	if (info->argsz > sizeof(*info)) {
		uint32_t argsz = info->argsz;
		void *grown = realloc(info, argsz);

		if (!grown)
			goto out;
		info = grown;
		memset(info, 0, argsz);
		info->argsz = argsz;
		if (ioctl(container, VFIO_IOMMU_GET_INFO, info))
			goto out;
	}
	if (!(info->flags & VFIO_IOMMU_INFO_CAPS) || !info->cap_offset)
		goto out;
	for (next = info->cap_offset; next && next + sizeof(*cap) <= info->argsz;
	     next = cap->next) {
		struct vfio_iommu_type1_info_cap_iova_range *iova;
		uint32_t i;

		cap = (struct vfio_info_cap_header *)((char *)info + next);
		if (cap->id != VFIO_IOMMU_TYPE1_INFO_CAP_IOVA_RANGE)
			continue;
		iova = (struct vfio_iommu_type1_info_cap_iova_range *)cap;
		if (next + sizeof(*iova) + (uint64_t)iova->nr_iovas * sizeof(iova->iova_ranges[0]) >
		    info->argsz)
			break;
		*ranges = calloc(iova->nr_iovas ? iova->nr_iovas : 1, sizeof(**ranges));
		if (!*ranges)
			break;
		for (i = 0; i < iova->nr_iovas; i++) {
			uint64_t end = iova->iova_ranges[i].end;

			/* VFIO's end is inclusive. */
			(*ranges)[count].start = iova->iova_ranges[i].start;
			(*ranges)[count].end = end == UINT64_MAX ? UINT64_MAX : end + 1;
			count++;
		}
		break;
	}
out:
	free(info);
	return count;
}

static int region_info(int device, unsigned int index, struct vfio_region_info **out)
{
	struct vfio_region_info *info = calloc(1, sizeof(*info));

	if (!info)
		return -ENOMEM;
	info->argsz = sizeof(*info);
	info->index = index;
	if (ioctl(device, VFIO_DEVICE_GET_REGION_INFO, info))
		goto fail;
	if (info->argsz > sizeof(*info)) {
		uint32_t argsz = info->argsz;
		void *grown = realloc(info, argsz);

		if (!grown) {
			free(info);
			return -ENOMEM;
		}
		info = grown;
		memset(info, 0, argsz);
		info->argsz = argsz;
		info->index = index;
		if (ioctl(device, VFIO_DEVICE_GET_REGION_INFO, info))
			goto fail;
	}
	*out = info;
	return 0;
fail:
	free(info);
	return -errno;
}

/* Map BAR0 whole, or only the sparse areas VFIO allows. */
static int map_bar(struct gc573_vfio *v, struct vfio_region_info *info)
{
	struct vfio_region_info_cap_sparse_mmap *sparse = NULL;
	uint32_t next, i;
	void *base;

	if (info->flags & VFIO_REGION_INFO_FLAG_CAPS) {
		for (next = info->cap_offset; next && next + 8 <= info->argsz;) {
			struct vfio_info_cap_header *cap =
				(struct vfio_info_cap_header *)((char *)info + next);

			if (cap->id == VFIO_REGION_INFO_CAP_SPARSE_MMAP)
				sparse = (struct vfio_region_info_cap_sparse_mmap *)cap;
			next = cap->next;
		}
	}
	if (!sparse) {
		base = mmap(NULL, GC573_BAR_BYTES, PROT_READ | PROT_WRITE, MAP_SHARED,
			    v->device, (off_t)v->bar_offset);
		if (base == MAP_FAILED)
			return -errno;
		v->bar = base;
		v->bar_whole = true;
		return 0;
	}
	if (sparse->nr_areas > GC573_MAX_AREAS)
		return -E2BIG;
	/* Reserve the whole window so area offsets stay BAR offsets. */
	base = mmap(NULL, GC573_BAR_BYTES, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	if (base == MAP_FAILED)
		return -errno;
	v->bar = base;
	for (i = 0; i < sparse->nr_areas; i++) {
		uint64_t offset = sparse->areas[i].offset, size = sparse->areas[i].size;

		if (!size)
			continue;
		if (offset > GC573_BAR_BYTES || size > GC573_BAR_BYTES - offset ||
		    mmap(v->bar + offset, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED,
			 v->device, (off_t)(v->bar_offset + offset)) == MAP_FAILED)
			return -EIO;
		v->areas[v->area_count].offset = offset;
		v->areas[v->area_count].size = size;
		v->area_count++;
	}
	return 0;
}

static void raise_memlock(void)
{
	struct rlimit limit;

	/* Without CAP_IPC_LOCK, type1 counts pinned pages against this. */
	if (!getrlimit(RLIMIT_MEMLOCK, &limit) && limit.rlim_cur < limit.rlim_max) {
		limit.rlim_cur = limit.rlim_max;
		setrlimit(RLIMIT_MEMLOCK, &limit);
	}
}

int gc573_vfio_open(const char *bdf, struct gc573_hw **out,
		    char *message, size_t message_size)
{
	struct vfio_group_status status = { .argsz = sizeof(status) };
	struct vfio_device_info device = { .argsz = sizeof(device) };
	struct vfio_region_info *config = NULL, *bar = NULL;
	struct gc573_iova_range *ranges = NULL;
	uint8_t space[256];
	uint64_t page = (uint64_t)sysconf(_SC_PAGESIZE);
	unsigned long vendor, devid, sub_vendor, sub_device;
	size_t range_count;
	struct gc573_vfio *v;
	char path[64];
	int group, ret;

	*out = NULL;
	if (strlen(bdf) >= sizeof(v->bdf)) {
		say(message, message_size, "PCI address %s is too long", bdf);
		return -EINVAL;
	}
	ret = gc573_vfio_locate("/sys", bdf, &group, message, message_size);
	if (ret)
		return ret;
	raise_memlock();
	v = calloc(1, sizeof(*v));
	if (!v) {
		say(message, message_size, "Out of memory");
		return -ENOMEM;
	}
	v->hw.ops = &vfio_ops;
	snprintf(v->bdf, sizeof(v->bdf), "%s", bdf);
	v->container = v->group = v->device = v->irq_fd = -1;
	v->iova.page = page;
	pthread_mutex_init(&v->config_lock, NULL);
	pthread_mutex_init(&v->dma_lock, NULL);

	v->container = open("/dev/vfio/vfio", O_RDWR | O_CLOEXEC);
	if (v->container < 0) {
		ret = -errno;
		say(message, message_size, ret == -ENOENT ?
		    "/dev/vfio/vfio does not exist; load the vfio-pci module (./install.sh --userspace sets this up)" :
		    "Cannot open /dev/vfio/vfio: %s", strerror(-ret));
		goto fail;
	}
	if (ioctl(v->container, VFIO_GET_API_VERSION) != VFIO_API_VERSION) {
		ret = -ENOTSUP;
		say(message, message_size, "The kernel's VFIO API version is not supported");
		goto fail;
	}
	snprintf(path, sizeof(path), "/dev/vfio/%d", group);
	v->group = open(path, O_RDWR | O_CLOEXEC);
	if (v->group < 0) {
		ret = -errno;
		if (ret == -EACCES || ret == -EPERM)
			say(message, message_size,
			    "No permission to open %s; the gc573d service hands it to your user when it starts (run ./install.sh --userspace, or start gc573d.service)",
			    path);
		else if (ret == -EBUSY)
			say(message, message_size,
			    "%s is already in use by another process (is another gc573d or a virtual machine using the card?)",
			    path);
		else if (ret == -ENOENT)
			say(message, message_size,
			    "%s does not exist; the card is not bound to vfio-pci; %s",
			    path, install_hint);
		else
			say(message, message_size, "Cannot open %s: %s", path, strerror(-ret));
		goto fail;
	}
	if (ioctl(v->group, VFIO_GROUP_GET_STATUS, &status)) {
		ret = -errno;
		say(message, message_size, "VFIO_GROUP_GET_STATUS on %s failed: %s",
		    path, strerror(-ret));
		goto fail;
	}
	if (!(status.flags & VFIO_GROUP_FLAGS_VIABLE)) {
		char who[64], driver[64];

		ret = -EBUSY;
		if (group_blocker("/sys", group, bdf, who, sizeof(who), driver, sizeof(driver)))
			say(message, message_size,
			    "IOMMU group %d is not usable because %s is bound to %s; unbind it or bind it to vfio-pci",
			    group, who, driver);
		else
			say(message, message_size,
			    "IOMMU group %d is not usable: another device in it is bound to a driver VFIO does not accept (see /sys/kernel/iommu_groups/%d/devices)",
			    group, group);
		goto fail;
	}
	if (ioctl(v->group, VFIO_GROUP_SET_CONTAINER, &v->container)) {
		ret = -errno;
		say(message, message_size, "Cannot attach IOMMU group %d to a VFIO container: %s",
		    group, strerror(-ret));
		goto fail;
	}
	ret = -ENOTSUP;
	if (ioctl(v->container, VFIO_CHECK_EXTENSION, VFIO_TYPE1v2_IOMMU) > 0)
		ret = ioctl(v->container, VFIO_SET_IOMMU, VFIO_TYPE1v2_IOMMU) ? -errno : 0;
	else if (ioctl(v->container, VFIO_CHECK_EXTENSION, VFIO_TYPE1_IOMMU) > 0)
		ret = ioctl(v->container, VFIO_SET_IOMMU, VFIO_TYPE1_IOMMU) ? -errno : 0;
	if (ret) {
		say(message, message_size,
		    "Cannot set up the type1 IOMMU for group %d: %s; check that the IOMMU is enabled and supports interrupt remapping",
		    group, strerror(-ret));
		goto fail;
	}
	range_count = iommu_ranges(v->container, &ranges, &page);
	if (page < (uint64_t)sysconf(_SC_PAGESIZE))
		page = (uint64_t)sysconf(_SC_PAGESIZE);
	ret = gc573_iova_init(&v->iova, ranges, range_count, page);
	free(ranges);
	if (ret) {
		say(message, message_size, "The IOMMU offers no usable DMA addresses below 4 GiB");
		goto fail;
	}
	v->device = ioctl(v->group, VFIO_GROUP_GET_DEVICE_FD, bdf);
	if (v->device < 0) {
		ret = -errno;
		v->device = -1;
		say(message, message_size, "Cannot get the VFIO device for %s: %s",
		    bdf, strerror(-ret));
		goto fail;
	}
	if (ioctl(v->device, VFIO_DEVICE_GET_INFO, &device) ||
	    !(device.flags & VFIO_DEVICE_FLAGS_PCI) ||
	    device.num_regions <= VFIO_PCI_CONFIG_REGION_INDEX) {
		ret = -ENODEV;
		say(message, message_size, "VFIO does not describe %s as a PCI device", bdf);
		goto fail;
	}
	ret = region_info(v->device, VFIO_PCI_CONFIG_REGION_INDEX, &config);
	if (!ret && pread(v->device, space, sizeof(space), (off_t)config->offset) != sizeof(space))
		ret = -EIO;
	if (ret) {
		say(message, message_size, "Cannot read the PCI configuration of %s", bdf);
		goto fail;
	}
	v->config_offset = config->offset;
	vendor = space[PCI_VENDOR_ID] | space[PCI_VENDOR_ID + 1] << 8;
	devid = space[PCI_DEVICE_ID] | space[PCI_DEVICE_ID + 1] << 8;
	sub_vendor = space[PCI_SUBSYSTEM_VENDOR_ID] | space[PCI_SUBSYSTEM_VENDOR_ID + 1] << 8;
	sub_device = space[PCI_SUBSYSTEM_ID] | space[PCI_SUBSYSTEM_ID + 1] << 8;
	if (vendor != GC573_VENDOR || devid != GC573_DEVICE ||
	    sub_vendor != GC573_VENDOR || sub_device != GC573_SUBSYSTEM_DEVICE) {
		ret = -ENODEV;
		say(message, message_size,
		    "%s reports %04lx:%04lx subsystem %04lx:%04lx in its configuration space, not a GC573",
		    bdf, vendor, devid, sub_vendor, sub_device);
		goto fail;
	}
	v->initial_command = (uint16_t)(space[PCI_COMMAND] | space[PCI_COMMAND + 1] << 8);
	v->pcie_cap = gc573_pcie_capability(space, sizeof(space));
	/* Do not take over a possibly running DMA engine. */
	if (v->initial_command & PCI_COMMAND_MASTER) {
		ret = -EBUSY;
		say(message, message_size,
		    "Bus mastering is already enabled on %s; refusing to take over a device that may be doing DMA",
		    bdf);
		goto fail;
	}
	v->command_owned = true;
	ret = region_info(v->device, VFIO_PCI_BAR0_REGION_INDEX, &bar);
	if (ret || bar->size != GC573_BAR_BYTES || !(bar->flags & VFIO_REGION_INFO_FLAG_MMAP) ||
	    !(bar->flags & VFIO_REGION_INFO_FLAG_READ) || !(bar->flags & VFIO_REGION_INFO_FLAG_WRITE)) {
		ret = -ENODEV;
		say(message, message_size,
		    "BAR0 of %s is not a %#x byte mappable region; refusing to drive it",
		    bdf, GC573_BAR_BYTES);
		goto fail;
	}
	v->bar_offset = bar->offset;
	/* vfio-pci refuses BAR access while memory decoding is off. */
	ret = command_update(v, PCI_COMMAND_MEMORY, 0);
	if (ret) {
		say(message, message_size, "Cannot enable memory decoding on %s", bdf);
		goto fail;
	}
	ret = map_bar(v, bar);
	if (ret) {
		say(message, message_size, "Cannot map BAR0 of %s: %s", bdf, strerror(-ret));
		goto fail;
	}
	free(config);
	free(bar);
	*out = &v->hw;
	return 0;
fail:
	free(config);
	free(bar);
	vfio_destroy(v);
	return ret;
}

/* ---- Readiness report ---------------------------------------------------- */

static bool has_ipc_lock(void)
{
	struct __user_cap_header_struct header = { _LINUX_CAPABILITY_VERSION_3, 0 };
	struct __user_cap_data_struct data[2] = { { 0 } };

	if (syscall(SYS_capget, &header, data))
		return false;
	return data[CAP_IPC_LOCK / 32].effective & (1U << (CAP_IPC_LOCK % 32));
}

static bool check_node(FILE *out, const char *path, const char *missing_fix)
{
	struct stat st;

	if (stat(path, &st)) {
		fprintf(out, "problem: %s does not exist; %s\n", path, missing_fix);
		return false;
	}
	if (faccessat(AT_FDCWD, path, R_OK | W_OK, AT_EACCESS)) {
		fprintf(out, "problem: this user cannot read and write %s; the gc573d service hands it to your user when it starts (run ./install.sh --userspace, or start gc573d.service)\n",
			path);
		return false;
	}
	fprintf(out, "ok: this user can read and write %s\n", path);
	return true;
}

int gc573_vfio_check_at(const char *sysfs, const char *dev, FILE *out)
{
	char bdf[64], message[512], path[PATH_MAX], devdir[PATH_MAX];
	char driver[64], name[64];
	struct rlimit limit;
	int problems = 0, group = -1;

	if (gc573_find_card_at(sysfs, bdf, sizeof(bdf), message, sizeof(message))) {
		fprintf(out, "problem: %s\n", message);
		problems++;
		bdf[0] = 0;
	} else {
		fprintf(out, "ok: found the AVerMedia GC573 at %s\n", bdf);
	}
	if (bdf[0]) {
		snprintf(devdir, sizeof(devdir), "%s/bus/pci/devices/%s", sysfs, bdf);
		link_name(devdir, "driver", driver, sizeof(driver));
		if (!strcmp(driver, "vfio-pci")) {
			fprintf(out, "ok: %s is bound to vfio-pci\n", bdf);
		} else {
			if (driver[0])
				fprintf(out, "problem: %s is bound to %s instead of vfio-pci; %s\n",
					bdf, driver, install_hint);
			else
				fprintf(out, "problem: %s is not bound to vfio-pci; %s\n",
					bdf, install_hint);
			problems++;
		}
		link_name(devdir, "iommu_group", name, sizeof(name));
		if (!name[0] || sscanf(name, "%d", &group) != 1) {
			fprintf(out, "problem: %s has no IOMMU group, so the IOMMU is off; enable VT-d or AMD-Vi in the firmware setup; on Intel also boot with intel_iommu=on, on AMD make sure amd_iommu=off is not set\n",
				bdf);
			problems++;
			group = -1;
		} else {
			fprintf(out, "ok: %s is in IOMMU group %d\n", bdf, group);
		}
	}
	if (group >= 0) {
		struct dirent *entry;
		DIR *dir;

		snprintf(path, sizeof(path), "%s/kernel/iommu_groups/%d/devices", sysfs, group);
		dir = opendir(path);
		while (dir && (entry = readdir(dir))) {
			char member[PATH_MAX + NAME_MAX + 2];

			if (entry->d_name[0] == '.' || !strcmp(entry->d_name, bdf))
				continue;
			snprintf(member, sizeof(member), "%s/%s", path, entry->d_name);
			link_name(member, "driver", driver, sizeof(driver));
			if (driver_shareable(driver)) {
				fprintf(out, "ok: %s shares IOMMU group %d and is %s%s, which VFIO accepts\n",
					entry->d_name, group, driver[0] ? "bound to " : "not bound to a driver",
					driver);
			} else {
				fprintf(out, "problem: %s shares IOMMU group %d and is bound to %s, which VFIO does not accept; unbind it or bind it to vfio-pci\n",
					entry->d_name, group, driver);
				problems++;
			}
		}
		if (dir)
			closedir(dir);
	}
	snprintf(path, sizeof(path), "%s/vfio/vfio", dev);
	if (!check_node(out, path, "load the vfio-pci module (./install.sh --userspace sets this up)"))
		problems++;
	if (group >= 0) {
		snprintf(path, sizeof(path), "%s/vfio/%d", dev, group);
		if (!check_node(out, path, "it appears once the card is bound to vfio-pci; run ./install.sh --userspace"))
			problems++;
	}
	if (has_ipc_lock()) {
		fprintf(out, "ok: this process has CAP_IPC_LOCK, so DMA memory can be pinned\n");
	} else if (!getrlimit(RLIMIT_MEMLOCK, &limit) &&
		   (limit.rlim_max == RLIM_INFINITY || limit.rlim_max >= GC573_PINNED_BYTES)) {
		fprintf(out, "ok: the locked-memory limit allows pinning the 64 MiB of DMA memory gc573d needs\n");
	} else {
		fprintf(out, "problem: the locked-memory limit (%llu KiB) is below the 64 MiB of DMA memory gc573d pins; the installed gc573d.service raises it (LimitMEMLOCK), so this only matters when starting gc573d by hand\n",
			(unsigned long long)(getrlimit(RLIMIT_MEMLOCK, &limit) ? 0 : limit.rlim_max / 1024));
		problems++;
	}
	return problems ? 1 : 0;
}

int gc573_vfio_check(FILE *out)
{
	return gc573_vfio_check_at("/sys", "/dev", out);
}
