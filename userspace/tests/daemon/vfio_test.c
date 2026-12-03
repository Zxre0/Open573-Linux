// SPDX-License-Identifier: GPL-2.0-only
/* Hardware-free parts of daemon/vfio.c against fake sysfs and /dev trees.
 *
 * Built and run by tools/test.sh.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "gc573d.h"
#include "vfio_internal.h"

void gc573_log(int priority, const char *format, ...)
{
	va_list args;

	(void)priority;
	va_start(args, format);
	vfprintf(stderr, format, args);
	va_end(args);
	fputc('\n', stderr);
}

static char root[256];

static void mkdirs(const char *path)
{
	char buf[PATH_MAX], *p;

	snprintf(buf, sizeof(buf), "%s", path);
	for (p = buf + 1; *p; p++) {
		if (*p == '/') {
			*p = 0;
			mkdir(buf, 0755);
			*p = '/';
		}
	}
	mkdir(buf, 0755);
}

static void put(const char *dir, const char *name, const char *text)
{
	char path[PATH_MAX];
	FILE *f;

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	f = fopen(path, "w");
	assert(f);
	fputs(text, f);
	fclose(f);
}

static void link_to(const char *target, const char *dir, const char *name)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/%s", dir, name);
	unlink(path);
	assert(!symlink(target, path));
}

static void reset_tree(void)
{
	char command[PATH_MAX + 16];

	snprintf(command, sizeof(command), "rm -rf '%s'/*", root);
	assert(!system(command));
}

/* A PCI device under PARENT (a directory below ROOT/devices), listed in
 * bus/pci/devices. Returns its directory in OUT.
 */
static void add_device(const char *parent, const char *bdf, unsigned int vendor,
		       unsigned int device, unsigned int sub_vendor, unsigned int sub_device,
		       const char *speed, const char *width, char *out, size_t size)
{
	char dir[PATH_MAX], text[32], bus[PATH_MAX];

	snprintf(dir, sizeof(dir), "%s/%s", parent, bdf);
	mkdirs(dir);
	snprintf(text, sizeof(text), "0x%04x\n", vendor);
	put(dir, "vendor", text);
	snprintf(text, sizeof(text), "0x%04x\n", device);
	put(dir, "device", text);
	snprintf(text, sizeof(text), "0x%04x\n", sub_vendor);
	put(dir, "subsystem_vendor", text);
	snprintf(text, sizeof(text), "0x%04x\n", sub_device);
	put(dir, "subsystem_device", text);
	if (speed)
		put(dir, "current_link_speed", speed);
	if (width)
		put(dir, "current_link_width", width);
	snprintf(bus, sizeof(bus), "%s/bus/pci/devices", root);
	mkdirs(bus);
	link_to(dir, bus, bdf);
	snprintf(out, size, "%s", dir);
}

static void bind(const char *dir, const char *driver)
{
	char path[PATH_MAX];

	snprintf(path, sizeof(path), "%s/bus/pci/drivers/%s", root, driver);
	mkdirs(path);
	link_to(path, dir, "driver");
}

static void join_group(const char *dir, const char *bdf, int group)
{
	char path[PATH_MAX], devices[PATH_MAX + 16];

	snprintf(path, sizeof(path), "%s/kernel/iommu_groups/%d", root, group);
	snprintf(devices, sizeof(devices), "%s/devices", path);
	mkdirs(devices);
	link_to(path, dir, "iommu_group");
	link_to(dir, devices, bdf);
}

/* The machine's topology: root port, switch up/down port, the card. */
static void build_chain(const char *card_speed, const char *bridge_speed,
			const char *bridge_width, char *card, size_t size)
{
	char host[PATH_MAX], rp[PATH_MAX], up[PATH_MAX], down[PATH_MAX];

	snprintf(host, sizeof(host), "%s/devices/pci0000:00", root);
	mkdirs(host);
	put(host, "current_link_speed", "Bogus, not a PCI device\n");
	add_device(host, "0000:00:02.1", 0x1022, 0x1483, 0, 0, "16.0 GT/s PCIe\n", "4\n",
		   rp, sizeof(rp));
	add_device(rp, "0000:03:00.0", 0x1b21, 0x2824, 0, 0, "16.0 GT/s PCIe\n", "4\n",
		   up, sizeof(up));
	add_device(up, "0000:04:00.0", 0x1b21, 0x2824, 0, 0, bridge_speed, bridge_width,
		   down, sizeof(down));
	add_device(down, "0000:05:00.0", 0x1461, 0x0054, 0x1461, 0x5730, card_speed, "4\n",
		   card, size);
	bind(rp, "pcieport");
	bind(up, "pcieport");
	bind(down, "pcieport");
}

static void test_find(void)
{
	char bdf[32], message[512], dir[PATH_MAX], host[PATH_MAX];

	reset_tree();
	assert(gc573_find_card_at(root, bdf, sizeof(bdf), message, sizeof(message)) == -ENOENT);
	assert(message[0]);

	snprintf(host, sizeof(host), "%s/devices/pci0000:00", root);
	add_device(host, "0000:00:01.0", 0x1022, 0x1482, 0, 0, NULL, NULL, dir, sizeof(dir));
	assert(gc573_find_card_at(root, bdf, sizeof(bdf), message, sizeof(message)) == -ENODEV);
	assert(strstr(message, "No AVerMedia GC573"));
	assert(!strchr(message, '\n'));

	/* Same chip, different board. */
	add_device(host, "0000:02:00.0", 0x1461, 0x0054, 0x1461, 0x5731, NULL, NULL,
		   dir, sizeof(dir));
	assert(gc573_find_card_at(root, bdf, sizeof(bdf), message, sizeof(message)) == -ENODEV);
	assert(strstr(message, "0000:02:00.0") && strstr(message, "1461:5731"));

	add_device(host, "0000:05:00.0", 0x1461, 0x0054, 0x1461, 0x5730, NULL, NULL,
		   dir, sizeof(dir));
	memset(bdf, 0, sizeof(bdf));
	assert(!gc573_find_card_at(root, bdf, sizeof(bdf), message, sizeof(message)));
	assert(!strcmp(bdf, "0000:05:00.0"));
	/* Too small a buffer is an error, not a truncated address. */
	assert(gc573_find_card_at(root, bdf, 8, message, sizeof(message)) == -ENAMETOOLONG);

	add_device(host, "0000:06:00.0", 0x1461, 0x0054, 0x1461, 0x5730, NULL, NULL,
		   dir, sizeof(dir));
	assert(gc573_find_card_at(root, bdf, sizeof(bdf), message, sizeof(message)) == -ENOTUNIQ);
	assert(strstr(message, "0000:05:00.0") && strstr(message, "0000:06:00.0"));
}

static void test_speed(void)
{
	assert(gc573_pcie_speed_mbps("2.5 GT/s PCIe") == 2000);
	assert(gc573_pcie_speed_mbps("5.0 GT/s PCIe") == 4000);
	assert(gc573_pcie_speed_mbps("5 GT/s") == 4000);
	assert(gc573_pcie_speed_mbps("8.0 GT/s PCIe") == 7876);
	assert(gc573_pcie_speed_mbps("16.0 GT/s PCIe") == 15753);
	assert(gc573_pcie_speed_mbps("32.0 GT/s PCIe") == 31507);
	assert(gc573_pcie_speed_mbps("64.0 GT/s PCIe") == 64000);
	assert(gc573_pcie_speed_mbps("Unknown") == 0);
	assert(gc573_pcie_speed_mbps("") == 0);
	assert(gc573_pcie_speed_mbps("5.0 MT/s") == 0);
	assert(gc573_pcie_speed_mbps("66 MHz PCI") == 0);
}

static void test_bandwidth(void)
{
	char card[PATH_MAX];

	/* This machine: Gen2 x4 card behind Gen4 x4 upstream links. */
	reset_tree();
	build_chain("5.0 GT/s PCIe\n", "5.0 GT/s PCIe\n", "4\n", card, sizeof(card));
	assert(gc573_bandwidth_at(root, "0000:05:00.0") == 16000);

	/* A narrower link upstream limits the card. */
	reset_tree();
	build_chain("5.0 GT/s PCIe\n", "8.0 GT/s PCIe\n", "1\n", card, sizeof(card));
	assert(gc573_bandwidth_at(root, "0000:05:00.0") == 7876);

	/* Unknown in the middle: the kernel takes 0 and then the next hop's
	 * value replaces it, so only the hops above count.
	 */
	reset_tree();
	build_chain("5.0 GT/s PCIe\n", "Unknown\n", "4\n", card, sizeof(card));
	assert(gc573_bandwidth_at(root, "0000:05:00.0") == 4 * 15753);

	/* Unknown on the card itself is overwritten by the first bridge. */
	reset_tree();
	build_chain("Unknown\n", "5.0 GT/s PCIe\n", "2\n", card, sizeof(card));
	assert(gc573_bandwidth_at(root, "0000:05:00.0") == 8000);

	assert(gc573_bandwidth_at(root, "0000:07:00.0") == 0);
}

static void test_iova(void)
{
	const uint64_t page = 4096, mib = 1 << 20;
	struct gc573_iova iova;
	uint64_t a, b, c, d, got[64];
	unsigned int i, round;

	/* Fallback window and natural alignment. */
	assert(!gc573_iova_init(&iova, NULL, 0, page));
	assert(iova.count == 1 && iova.free[0].start == GC573_IOVA_FLOOR &&
	       iova.free[0].end == GC573_IOVA_FALLBACK_END);
	assert(!gc573_iova_alloc(&iova, 1, &a));
	assert(a == GC573_IOVA_FLOOR);
	assert(!gc573_iova_alloc(&iova, 11 * mib, &b));
	assert(!(b & (16 * mib - 1)) && b >= a + page);
	assert(!gc573_iova_alloc(&iova, 3 * page, &c));
	assert(!(c & (4 * page - 1)) && c >= a + page && c + 3 * page <= b);
	assert(!gc573_iova_alloc(&iova, 256 * 1024, &d));
	assert(!(d & (256 * 1024 - 1)));
	assert(gc573_iova_alloc(&iova, 0, &d) == -ENOSPC);

	/* Freed space is reused and coalesces back to one range. */
	gc573_iova_free(&iova, b, 11 * mib);
	assert(!gc573_iova_alloc(&iova, 11 * mib, &got[0]) && got[0] == b);
	gc573_iova_free(&iova, got[0], 11 * mib);
	gc573_iova_free(&iova, c, 3 * page);
	gc573_iova_free(&iova, a, 1);
	gc573_iova_free(&iova, d, 256 * 1024);
	assert(iova.count == 1 && iova.free[0].start == GC573_IOVA_FLOOR &&
	       iova.free[0].end == GC573_IOVA_FALLBACK_END);

	/* The engine's working set, created and destroyed many times. */
	for (round = 0; round < 500; round++) {
		for (i = 0; i < 4; i++)
			assert(!gc573_iova_alloc(&iova, 11 * mib + 123, &got[i]));
		assert(!gc573_iova_alloc(&iova, 256 * 1024, &got[4]));
		assert(!gc573_iova_alloc(&iova, 8192, &got[5]));
		assert(!gc573_iova_alloc(&iova, 8192, &got[6]));
		for (i = 0; i < 7; i++)
			assert(got[i] + 11 * mib <= GC573_IOVA_FALLBACK_END);
		/* Free in a different order each round. */
		for (i = 0; i < 7; i++) {
			unsigned int k = (i + round) % 7;

			gc573_iova_free(&iova, got[k], k < 4 ? 11 * mib + 123 : k == 4 ? 256 * 1024 : 8192);
		}
		assert(iova.count == 1);
	}
	gc573_iova_destroy(&iova);

	/* Exhaustion in a 16-page window. */
	{
		struct gc573_iova_range small = { GC573_IOVA_FLOOR, GC573_IOVA_FLOOR + 16 * page };

		assert(!gc573_iova_init(&iova, &small, 1, page));
		assert(!gc573_iova_alloc(&iova, 8 * page, &a));
		assert(!gc573_iova_alloc(&iova, 8 * page, &b));
		assert(gc573_iova_alloc(&iova, page, &c) == -ENOSPC);
		gc573_iova_free(&iova, a, 8 * page);
		/* 9 pages align to 16: no room even though 8 are free. */
		assert(gc573_iova_alloc(&iova, 9 * page, &c) == -ENOSPC);
		for (i = 0; i < 8; i++)
			assert(!gc573_iova_alloc(&iova, page, &got[i]) && got[i] == a + i * page);
		assert(gc573_iova_alloc(&iova, page, &c) == -ENOSPC);
		gc573_iova_destroy(&iova);
	}

	/* A reserved hole: the first window is too small for 4 aligned pages,
	 * ranges reach into low memory and above 4 GiB, and VFIO's order is
	 * not assumed.
	 */
	{
		struct gc573_iova_range ranges[] = {
			{ GC573_IOVA_FLOOR + 0x10000, GC573_IOVA_FLOOR + 0x20000 },
			{ 0, GC573_IOVA_FLOOR + 3 * page },
			{ 0x200000000ULL, 0x300000000ULL },
		};

		assert(!gc573_iova_init(&iova, ranges, 3, page));
		assert(iova.count == 2 && iova.free[0].start == GC573_IOVA_FLOOR);
		assert(!gc573_iova_alloc(&iova, 4 * page, &a));
		assert(a == GC573_IOVA_FLOOR + 0x10000);
		assert(!gc573_iova_alloc(&iova, page, &b) && b == GC573_IOVA_FLOOR);
		assert(gc573_iova_alloc(&iova, 0x20000, &c) == -ENOSPC);
		gc573_iova_destroy(&iova);
	}

	/* A window just below 4 GiB, as the x86 MSI hole leaves one. */
	{
		struct gc573_iova_range ranges[] = {
			{ 0, 0xfee00000ULL }, { 0xfef00000ULL, 0x1000000000ULL },
		};

		assert(!gc573_iova_init(&iova, ranges, 2, page));
		assert(iova.count == 2 && iova.free[1].end == GC573_IOVA_LIMIT);
		gc573_iova_destroy(&iova);
	}

	/* Nothing usable in [floor, 4 GiB). */
	{
		struct gc573_iova_range high = { 0x100000000ULL, 0x200000000ULL };
		struct gc573_iova_range low = { 0, GC573_IOVA_FLOOR };

		assert(gc573_iova_init(&iova, &high, 1, page) == -ENOSPC);
		assert(gc573_iova_init(&iova, &low, 1, page) == -ENOSPC);
	}
}

static void test_capability(void)
{
	uint8_t config[256];

	memset(config, 0, sizeof(config));
	assert(!gc573_pcie_capability(config, sizeof(config)));
	config[0x06] = 0x10; /* capability list present */
	config[0x34] = 0x40;
	config[0x40] = 0x01; config[0x41] = 0x50; /* power management */
	config[0x50] = 0x05; config[0x51] = 0x70; /* MSI */
	config[0x70] = 0x10; config[0x71] = 0x00; /* PCI Express */
	assert(gc573_pcie_capability(config, sizeof(config)) == 0x70);
	/* The low two pointer bits are reserved. */
	config[0x51] = 0x73;
	assert(gc573_pcie_capability(config, sizeof(config)) == 0x70);
	/* Without the status bit the pointer is meaningless. */
	config[0x06] = 0;
	assert(!gc573_pcie_capability(config, sizeof(config)));
	config[0x06] = 0x10;
	/* A loop ends without finding anything. */
	config[0x51] = 0x40;
	assert(!gc573_pcie_capability(config, sizeof(config)));
	/* A pointer into the header ends the walk. */
	config[0x51] = 0x20;
	assert(!gc573_pcie_capability(config, sizeof(config)));
	/* All ones: a device that fell off the bus. */
	memset(config, 0xff, sizeof(config));
	assert(!gc573_pcie_capability(config, sizeof(config)));
	assert(!gc573_pcie_capability(config, 16));
}

static char *report(const char *dev, int *ret)
{
	char *text = NULL;
	size_t size = 0;
	FILE *out = open_memstream(&text, &size);
	const char *line;

	assert(out);
	*ret = gc573_vfio_check_at(root, dev, out);
	fclose(out);
	/* One finding per line, each with a verdict. */
	for (line = text; *line; line = strchr(line, '\n') + 1) {
		assert(!strncmp(line, "ok: ", 4) || !strncmp(line, "problem: ", 9));
		assert(strchr(line, '\n'));
	}
	return text;
}

static void test_check(void)
{
	char card[PATH_MAX], dev[PATH_MAX], vfio[PATH_MAX + 8], other[PATH_MAX];
	char down[PATH_MAX], message[512];
	char *text;
	int ret, group = -1;

	reset_tree();
	build_chain("5.0 GT/s PCIe\n", "5.0 GT/s PCIe\n", "4\n", card, sizeof(card));
	snprintf(down, sizeof(down), "%s/devices/pci0000:00/0000:00:02.1/0000:03:00.0/0000:04:00.0",
		 root);
	join_group(down, "0000:04:00.0", 16);
	join_group(card, "0000:05:00.0", 16);
	snprintf(dev, sizeof(dev), "%s/dev", root);
	snprintf(vfio, sizeof(vfio), "%s/vfio", dev);
	mkdirs(vfio);
	put(vfio, "vfio", "");

	/* Unbound card: the situation on this machine before install.sh. */
	text = report(dev, &ret);
	fputs(text, stdout);
	assert(ret);
	assert(strstr(text, "ok: found the AVerMedia GC573 at 0000:05:00.0\n"));
	assert(strstr(text, "problem: 0000:05:00.0 is not bound to vfio-pci; run ./install.sh"));
	assert(strstr(text, "ok: 0000:05:00.0 is in IOMMU group 16\n"));
	assert(strstr(text, "ok: 0000:04:00.0 shares IOMMU group 16 and is bound to pcieport"));
	assert(strstr(text, "/dev/vfio/vfio\n"));
	assert(strstr(text, "problem: ") && strstr(text, "/dev/vfio/16 does not exist"));
	free(text);
	assert(gc573_vfio_locate(root, "0000:05:00.0", &group, message, sizeof(message)) == -ENODEV);
	assert(strstr(message, "not bound to vfio-pci") && strstr(message, "./install.sh"));
	assert(!strchr(message, '\n'));

	/* Bound elsewhere. */
	bind(card, "gc573_native");
	assert(gc573_vfio_locate(root, "0000:05:00.0", &group, message, sizeof(message)) == -EBUSY);
	assert(strstr(message, "gc573_native"));

	/* Bound to vfio-pci with the group node present. */
	bind(card, "vfio-pci");
	put(vfio, "16", "");
	assert(!gc573_vfio_locate(root, "0000:05:00.0", &group, message, sizeof(message)));
	assert(group == 16);
	text = report(dev, &ret);
	assert(strstr(text, "ok: 0000:05:00.0 is bound to vfio-pci\n"));
	assert(strstr(text, "/dev/vfio/16\n") && strstr(text, "ok: this user can read and write"));
	/* Only the memory lock finding depends on who runs the test. */
	{
		const char *p = strstr(text, "problem: ");

		assert(!p || strstr(p, "locked-memory"));
		assert(!!p == !!ret);
	}
	free(text);

	/* Something unacceptable shares the group. */
	add_device(down, "0000:05:00.1", 0x1461, 0x0055, 0, 0, NULL, NULL, other, sizeof(other));
	join_group(other, "0000:05:00.1", 16);
	bind(other, "snd_hda_intel");
	assert(gc573_vfio_locate(root, "0000:05:00.0", &group, message, sizeof(message)) == -EBUSY);
	assert(strstr(message, "0000:05:00.1") && strstr(message, "snd_hda_intel"));
	text = report(dev, &ret);
	assert(ret);
	assert(strstr(text, "problem: 0000:05:00.1 shares IOMMU group 16 and is bound to snd_hda_intel"));
	free(text);

	/* No IOMMU. */
	reset_tree();
	build_chain("5.0 GT/s PCIe\n", "5.0 GT/s PCIe\n", "4\n", card, sizeof(card));
	bind(card, "vfio-pci");
	assert(gc573_vfio_locate(root, "0000:05:00.0", &group, message, sizeof(message)) == -ENODEV);
	assert(strstr(message, "IOMMU"));
	text = report(dev, &ret);
	assert(ret && strstr(text, "problem: 0000:05:00.0 has no IOMMU group"));
	assert(strstr(text, "/dev/vfio/vfio does not exist"));
	free(text);

	/* No card at all still reports the rest. */
	reset_tree();
	text = report(dev, &ret);
	assert(ret && !strncmp(text, "problem: ", 9));
	free(text);
}

int main(void)
{
	char base[] = "/tmp/gc573_vfio_test.XXXXXX";

	assert(mkdtemp(base));
	snprintf(root, sizeof(root), "%s", base);
	test_find();
	test_speed();
	test_bandwidth();
	test_iova();
	test_capability();
	test_check();
	reset_tree();
	rmdir(root);
	puts("vfio_test: ok");
	return 0;
}
