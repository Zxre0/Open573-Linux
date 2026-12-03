/* SPDX-License-Identifier: GPL-2.0-only */
/* State of one card load: its options, the capture engine, the background
 * HDMI worker and the result of every diagnostic step. Private to card.c
 * and status.c.
 */
#ifndef GC573_CARD_H
#define GC573_CARD_H
#include <pthread.h>
#include "gc573d.h"
#include "gc573_i2c.h"
#include "gc573_hdmi.h"
#include "gc573_passthrough.h"
#include "gc573_sink.h"

/* Identity, two legacy control/status pairs, and block I2C status.
 * Exclude data/FIFO registers, which can consume data when read.
 */
#define GC573_ACCESS_OFFSETS { 0x000, 0x108, 0x110, 0x128, 0x130, 0x1a4 }
#define GC573_ACCESS_COUNT 6

struct gc573_card {
	struct gc573_hw *hw;
	struct gc573_options options;
	struct gc573_engine *capture;

	/* Background HDMI worker; it sleeps on hdmi_wake between polls. */
	pthread_t hdmi_thread;
	bool hdmi_thread_started;
	pthread_mutex_t hdmi_wake_mutex;
	pthread_cond_t hdmi_wake; /* CLOCK_MONOTONIC; signalled to stop early */
	bool hdmi_stop;

	struct gc573_hdmi hdmi;
	struct gc573_block_io hdmi_io;
	bool hdmi_ready; /* use __atomic_load_n/__atomic_store_n */
	pthread_mutex_t control_mutex;
	unsigned int combined_phase, combined_changes, combined_format_waits;
	unsigned int combined_period;
	int combined_error;
	int passthrough_error;
	struct gc573_passthrough_result passthrough;
	int receiver_video_error;
	struct gc573_receiver_video_result receiver_video;
	uint16_t initial_command;
	uint32_t samples[GC573_MAX_READS];
	unsigned int mmio_writes;
	/* Longest gap observed between a read START and its first status
	 * sample, and how often it exceeded the trusted bound (see card.c).
	 */
	unsigned int start_read_max_us, start_read_late;
	int i2c_error;
	struct gc573_i2c_result i2c;
	uint8_t access_byte[GC573_ACCESS_COUNT];
	uint32_t access_word[GC573_ACCESS_COUNT];
	int block_error;
	struct gc573_block_result block;
	int gpio_error;
	struct gc573_gpio_result gpio;
	struct gc573_receiver_result receiver;
	int signal_error;
	struct gc573_signal_result signal;
	int write_test_error;
	struct gc573_write_test_result write_test;
	int init_error;
	struct gc573_init_result init;
	int cal_error;
	struct gc573_cal_result cal;
	int clock_error;
	struct gc573_clock_result clock;
	int timing_error;
	struct gc573_timing_result timing;
	int edid_error;
	struct gc573_edid_result edid;
	int ddc_error;
	struct gc573_ddc_result ddc;
	int input_error;
	struct gc573_input_result input;
	int splitter_error;
	struct gc573_splitter_result splitter;
	struct gc573_splitter_start_result splitter_start;
	int splitter_prepare_error;
	struct gc573_splitter_prepare_result splitter_prepare;
	int splitter_clock_error;
	struct gc573_splitter_clock_result splitter_clock;
	int splitter_edid_error;
	struct gc573_splitter_edid_result splitter_edid;
	int splitter_video_error;
	struct gc573_splitter_video_result splitter_video;
	int splitter_hpd_error;
	struct gc573_splitter_hpd_result splitter_hpd;
	int sink_error;
	struct gc573_sink_result sink;
	struct gc573_passthrough_state external;
	int splitter_link_error;
	struct gc573_splitter_link_result splitter_link;
	int splitter_ports_error;
	struct gc573_splitter_ports_result splitter_ports;
	int splitter_tx_error;
	struct gc573_splitter_tx_result splitter_tx;
	int splitter_finish_error;
	struct gc573_splitter_finish_result splitter_finish;
	int splitter_setup_error;
	struct gc573_splitter_setup_result splitter_setup;
	int splitter_cal_error;
	struct gc573_splitter_cal_result splitter_cal;
	int splitter_map_error;
	struct gc573_splitter_map_result splitter_map;
	int splitter_timing_error;
	struct gc573_splitter_timing_result splitter_timing;
};

/* status.c helper: print N bytes as "aa bb cc". */
void gc573_print_hex(FILE *out, const unsigned char *bytes, size_t count);

#endif
