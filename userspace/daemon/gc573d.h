/* SPDX-License-Identifier: GPL-2.0-only */
/* GC573 userspace driver (gc573d): interfaces shared by the daemon's parts.
 *
 * Hardware access goes through the in-tree vfio-pci driver; no out-of-tree
 * kernel module is involved. Video and audio are published as PipeWire
 * sources. The register protocol in driver/ is shared unchanged.
 *
 *   vfio.c     struct gc573_hw for the real card
 *   engine.c   video/audio DMA engines, IRQ thread, RGB keepalive
 *   card.c     one "load" of the card: a diagnostic probe or the capture device
 *   status.c   key=value status text
 *   startup.c  checked cold start, resume and mode switching
 *   pw.c       PipeWire video and audio source nodes
 *   control.c  control socket
 *   main.c     command line and lifecycle
 */
#ifndef GC573D_H
#define GC573D_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include "gc573_block.h"

#define GC573D_VERSION "0.48.0"
#define GC573_BAR_BYTES 0x80000U
#define GC573_FPGA_ID 0x20201015U
#define GC573_BOARD_REVISION 0x57300102U

/* ---- Logging ---------------------------------------------------------- */

/* PRIORITY is a syslog level (LOG_ERR, LOG_WARNING, LOG_INFO, LOG_DEBUG).
 * Lines go to stderr with a "<N>" prefix, which journald understands.
 * Thread-safe. A trailing newline is added.
 */
void gc573_log(int priority, const char *format, ...)
	__attribute__((format(printf, 2, 3)));
/* The most recent LOG_ERR (or more severe) message, for status replies. */
void gc573_log_last_error(char *message, size_t size);

/* ---- Hardware access --------------------------------------------------- */

/* Pinned memory the device can reach. IOVA is what goes into FPGA registers
 * and descriptors; it never comes from a guess about physical addresses.
 */
struct gc573_dma {
	void *cpu;
	uint64_t iova;
	size_t bytes;
};

struct gc573_hw;
struct gc573_hw_ops {
	/* BAR0 access. OFFSET is a byte offset below GC573_BAR_BYTES. */
	uint32_t (*read32)(struct gc573_hw *hw, unsigned int offset);
	void (*write32)(struct gc573_hw *hw, unsigned int offset, uint32_t value);
	uint8_t (*read8)(struct gc573_hw *hw, unsigned int offset);
	void (*write8)(struct gc573_hw *hw, unsigned int offset, uint8_t value);
	/* Route interrupt vector 0 (MSI-X, else MSI) to an eventfd. Returns the
	 * eventfd (owned by HW; valid until irq_disable/close) or -errno. Each
	 * interrupt adds one to the eventfd counter.
	 */
	int (*irq_enable)(struct gc573_hw *hw);
	void (*irq_disable)(struct gc573_hw *hw);
	/* PCI bus mastering, as pci_set_master()/pci_clear_master(). */
	int (*set_master)(struct gc573_hw *hw, bool enable);
	/* As pci_wait_for_pending_transaction(): 1 once the device reports no
	 * pending transactions, 0 if it still does after the bounded wait.
	 */
	int (*wait_pending)(struct gc573_hw *hw);
	/* As pcie_bandwidth_available(): Mb/s of the narrowest upstream link. */
	unsigned int (*bandwidth_mbps)(struct gc573_hw *hw);
	/* The PCI command register as it was before this process touched it. */
	uint16_t (*initial_command)(struct gc573_hw *hw);
	/* Zeroed, page-aligned, pinned memory. The IOVA is below 4 GiB,
	 * contiguous for the whole allocation, and aligned to the allocation
	 * size rounded up to a power of two (as the kernel DMA API aligns).
	 * Returns 0 or -errno. Free only after the device has stopped using it.
	 */
	int (*dma_alloc)(struct gc573_hw *hw, size_t bytes, struct gc573_dma *out);
	void (*dma_free)(struct gc573_hw *hw, struct gc573_dma *dma);
	/* PCI address such as "0000:05:00.0". */
	const char *(*name)(struct gc573_hw *hw);
	void (*close)(struct gc573_hw *hw);
};
struct gc573_hw {
	const struct gc573_hw_ops *ops;
};

static inline uint32_t gc573_read32(struct gc573_hw *hw, unsigned int offset)
{
	return hw->ops->read32(hw, offset);
}
static inline void gc573_write32(struct gc573_hw *hw, unsigned int offset, uint32_t value)
{
	hw->ops->write32(hw, offset, value);
}

/* vfio.c. Find the single supported card (1461:0054, subsystem 1461:5730)
 * in sysfs. BDF receives the PCI address. Returns 0 or -errno with a
 * user-facing explanation in MESSAGE.
 */
int gc573_find_card(char *bdf, size_t bdf_size, char *message, size_t message_size);
/* Open the card through vfio-pci. Checks identity and BAR0 layout, refuses a
 * device whose bus mastering is already enabled, enables memory decoding and
 * maps BAR0. MESSAGE explains failures in terms the user can act on (not
 * bound to vfio-pci, no permission, IOMMU disabled, memory lock limit...).
 */
int gc573_vfio_open(const char *bdf, struct gc573_hw **out,
		    char *message, size_t message_size);
/* Read-only readiness report for "gc573d --check"; returns 0 when the card
 * could be opened. Never opens the device or changes anything.
 */
int gc573_vfio_check(FILE *out);

/* ---- Media: what the engine produces and PipeWire consumes ------------- */

/* One complete BGR24 frame (B, G, R byte order; full range sRGB; rows top
 * to bottom, stride width*3). DATA is valid only during the callback.
 */
struct gc573_frame {
	const uint8_t *data;
	unsigned int width, height, bytes;
	uint64_t sequence;
	uint64_t monotonic_ns; /* CLOCK_MONOTONIC at completion */
};

/* Called from the source's own threads. Callbacks must return promptly and
 * must not call back into the source (no video_stop from inside frame()).
 */
struct gc573_video_sink {
	void *ctx;
	void (*frame)(void *ctx, const struct gc573_frame *frame);
	/* The HDMI input went away or changed geometry; frames resume by
	 * themselves when a supported input returns.
	 */
	void (*source_change)(void *ctx);
	/* Streaming stopped on an unrecoverable error (negative errno). */
	void (*error)(void *ctx, int error);
};

/* 48 kHz stereo S16LE, delivered in 10 ms periods (480 frames). Called from
 * the interrupt thread: never block.
 */
struct gc573_audio_sink {
	void *ctx;
	void (*period)(void *ctx, const int16_t *samples, unsigned int frames);
	void (*error)(void *ctx, int error);
};

/* A capture source as PipeWire sees it: the real engine or the test pattern.
 * start/stop calls for one stream never overlap; after a stop returns, no
 * further sink callbacks are made for that stream.
 */
struct gc573_source_ops {
	/* Highest capture rate for a size; 0 when the size is unavailable. */
	unsigned int (*max_fps)(void *ctx, unsigned int width, unsigned int height);
	/* Size and rate to offer first (the current input when supported). */
	void (*preferred)(void *ctx, unsigned int *width, unsigned int *height,
			  unsigned int *fps);
	/* Sizes: 1920x1080, 1280x720 and, when max_fps allows, 2560x1440.
	 * FPS is quantized by the source (see gc573_capture_rate()).
	 */
	int (*video_start)(void *ctx, unsigned int width, unsigned int height,
			   unsigned int fps, const struct gc573_video_sink *sink);
	void (*video_stop)(void *ctx);
	int (*audio_start)(void *ctx, const struct gc573_audio_sink *sink);
	void (*audio_stop)(void *ctx);
};
struct gc573_source {
	void *ctx;
	const struct gc573_source_ops *ops;
};

/* ---- engine.c ---------------------------------------------------------- */

struct gc573_engine;
/* Validates the idle FPGA, allocates DMA memory, programs the RGB LEDs and
 * starts the interrupt and keepalive threads. IO supplies the I2C
 * transactions, readiness gate and control lock. With STREAM false, one
 * diagnostic frame is captured instead (capture_once). NATIVE_1440P offers
 * 2560x1440 where the PCIe link allows it; pass it only for the scaled HDMI
 * profile, the one in which the source can send that size. Always returns
 * an object unless out of memory; inspect gc573_engine_error().
 */
struct gc573_engine *gc573_engine_create(struct gc573_hw *hw,
	const struct gc573_block_io *io, bool stream, bool native_1440p,
	bool experimental_144hz);
void gc573_engine_destroy(struct gc573_engine *engine);
int gc573_engine_error(struct gc573_engine *engine);
/* True when the capture source was set up and is usable. */
bool gc573_engine_registered(struct gc573_engine *engine);
/* Valid while the engine exists; ctx is the engine. */
struct gc573_source gc573_engine_source(struct gc573_engine *engine);
/* RGB LEDs. MODE 0 rainbow, 1 solid, 2 off; COLOR 0xRRGGBB; BRIGHTNESS 0..100.
 * Returns 0 or -errno and keeps the previous settings on failure.
 */
int gc573_engine_led(struct gc573_engine *engine, unsigned int mode,
		     unsigned int color, unsigned int brightness);
/* The capture_once diagnostic frame; returns bytes copied or -ENODATA. */
long gc573_engine_frame(struct gc573_engine *engine, void *buffer, size_t size);
/* The capture_*, audio_*, led_* and input_* status lines. */
void gc573_engine_status(struct gc573_engine *engine, FILE *out);

/* testsrc.c: synthetic moving picture and a quiet tone, no hardware. */
struct gc573_testsrc;
struct gc573_testsrc *gc573_testsrc_create(void);
void gc573_testsrc_destroy(struct gc573_testsrc *testsrc);
struct gc573_source gc573_testsrc_source(struct gc573_testsrc *testsrc);

/* ---- pw.c -------------------------------------------------------------- */

struct gc573_pw;
/* Start a PipeWire thread loop and publish two nodes:
 *   Video/Source  node.name "gc573_video"  "AVerMedia GC573"
 *   Audio/Source  node.name "gc573_audio"  "AVerMedia GC573 HDMI Audio"
 * A missing or restarting PipeWire is not an error: the connection is
 * retried in the background. Returns 0 or -errno for real setup failures.
 */
int gc573_pw_create(struct gc573_pw **out);
/* Attach a source (copied), or detach with NULL. Returns once the previous
 * source is no longer in use, so its owner may destroy it. Streams that
 * consumers already opened carry over to the new source.
 */
void gc573_pw_set_source(struct gc573_pw *pw, const struct gc573_source *source);
void gc573_pw_status(struct gc573_pw *pw, FILE *out);
void gc573_pw_destroy(struct gc573_pw *pw);

/* ---- card.c / status.c -------------------------------------------------- */

#define GC573_MAX_READS 16
/* Mutually exclusive actions for one load. The names are also keys of the
 * status text, which tools match exactly.
 */
#define GC573_ACTIONS(X) \
	X(inspect_access) X(probe_i2c) X(probe_block) X(prepare_gpio) \
	X(probe_receiver) X(probe_signal) X(probe_write) X(initialize_receiver) \
	X(calibrate_receiver) X(probe_clock) X(program_timing) X(probe_edid) \
	X(configure_edid) X(start_input) X(probe_splitter) X(start_splitter) \
	X(prepare_splitter) X(probe_splitter_clock) X(program_splitter_timing) \
	X(configure_splitter_map) X(calibrate_splitter_rx) X(setup_splitter_rx) \
	X(finish_splitter_rx) X(prepare_splitter_tx) X(initialize_splitter_ports) \
	X(initialize_splitter_tx) X(finish_splitter_tx) X(probe_splitter_link) \
	X(request_splitter_hpd) X(probe_splitter_edid) X(enable_splitter_edid) \
	X(activate_splitter_port1) X(measure_splitter_video) \
	X(configure_splitter_video) X(output_splitter_video) \
	X(probe_receiver_video) X(output_receiver_video) \
	X(restore_capture_profile) X(probe_sink) X(capture_once) X(capture_video)

struct gc573_options {
#define GC573_OPTION_FIELD(name) bool name;
	GC573_ACTIONS(GC573_OPTION_FIELD)
#undef GC573_OPTION_FIELD
	bool experimental_144hz, scaled_capture, passthrough_only;
	unsigned int hdmi_start_phase;
	unsigned int splitter_tx_port; /* 1 internal (default), 2 external */
	unsigned int read_offsets[GC573_MAX_READS], read_count;
};

struct gc573_card;
/* Validate OPTIONS, then run the selected diagnostic once, or create the
 * capture engine and start the background HDMI worker. HW stays open and
 * owned by the caller. Returns 0 with *OUT set, or a negative errno (nothing
 * stays loaded).
 */
int gc573_card_load(struct gc573_hw *hw, const struct gc573_options *options,
		    struct gc573_card **out);
/* Stop the HDMI worker and the engine, then restore the HDMI profile a
 * scaled or passthrough load changed.
 */
void gc573_card_unload(struct gc573_card *card);
/* NULL for diagnostic loads. */
struct gc573_engine *gc573_card_engine(struct gc573_card *card);
/* The complete key=value status text of this load. */
void gc573_card_status(struct gc573_card *card, FILE *out);

/* ---- startup.c ---------------------------------------------------------- */

enum gc573_mode {
	GC573_MODE_CAPTURE,
	GC573_MODE_SCALED,
	GC573_MODE_PASSTHROUGH,
	GC573_MODE_EXPERIMENTAL_144HZ,
};
const char *gc573_mode_name(enum gc573_mode mode);
int gc573_mode_parse(const char *name, enum gc573_mode *mode);

#define GC573_STARTUP_WAITING 75 /* temporary: call again after a short delay */

struct gc573_startup;
/* STATE_DIR holds the startup checkpoint; it must survive daemon restarts
 * within one boot. BEFORE_UNLOAD(ctx) is called before a loaded card is
 * unloaded so its engine can be detached from PipeWire first.
 */
struct gc573_startup *gc573_startup_create(struct gc573_hw *hw, const char *state_dir,
	void (*before_unload)(void *ctx), void *ctx);
/* Bring the card to MODE from whatever state it is in, one checked step at
 * a time (see docs/protocol.md). Returns 0 when the capture device is
 * loaded (HDMI setup may continue in the background), GC573_STARTUP_WAITING,
 * or a negative errno after logging why startup stopped.
 */
int gc573_startup_run(struct gc573_startup *startup, enum gc573_mode mode);
/* Run one named diagnostic step ("receiver-id", "fpga-status", ...; see
 * docs/testing.md) and write its status text to OUT.
 */
int gc573_startup_probe(struct gc573_startup *startup, const char *name, FILE *out);
/* The currently loaded card, or NULL. */
struct gc573_card *gc573_startup_card(struct gc573_startup *startup);
/* Unload whatever is loaded (calls BEFORE_UNLOAD first) and free. */
void gc573_startup_destroy(struct gc573_startup *startup);

/* ---- control.c ----------------------------------------------------------
 * Unix stream socket, mode 0600: /run/gc573/control.sock when started by
 * the system service, $XDG_RUNTIME_DIR/gc573/control.sock otherwise.
 * A client sends one line and reads the reply until EOF:
 *   status                        key=value lines (daemon, PipeWire, card)
 *   rgb MODE COLOR BRIGHTNESS     MODE 0..2, COLOR decimal or 0x hex, 0..100
 *   mode NAME                     capture | scaled | passthrough | experimental-144hz
 *   version
 * Replies to commands other than status start with "ok" or "error: reason".
 */
#define GC573_SERVICE_SOCKET "/run/gc573/control.sock"
struct gc573_control;
struct gc573_control_handlers {
	void *ctx;
	void (*status)(void *ctx, FILE *out);
	int (*rgb)(void *ctx, unsigned int mode, unsigned int color, unsigned int brightness);
	/* Request a mode switch; MESSAGE receives the reason on failure. */
	int (*mode)(void *ctx, enum gc573_mode mode, char *message, size_t message_size);
};
/* Where this process would serve the socket: under $RUNTIME_DIRECTORY (set
 * by systemd for the service) or $XDG_RUNTIME_DIR/gc573. Returns 0 or -errno.
 */
int gc573_control_path(char *path, size_t size);
int gc573_control_create(struct gc573_control **out, const char *path,
			 const struct gc573_control_handlers *handlers);
/* For the main poll loop. */
int gc573_control_fd(struct gc573_control *control);
/* Accept one pending client; call when the fd is readable. The request is
 * answered on its own thread, so handlers run concurrently and may block.
 */
void gc573_control_serve(struct gc573_control *control);
/* Waits for clients still being answered; unblock their handlers first. */
void gc573_control_destroy(struct gc573_control *control);
/* Client side, for "gc573d status" and friends: send LINE to the socket at
 * PATH, copy the reply to OUT. Returns 0, or -errno when nothing listens.
 */
int gc573_control_request(const char *path, const char *line, FILE *out);

#endif
