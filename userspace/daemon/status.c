// SPDX-License-Identifier: GPL-2.0-only
/* Key=value status text of one card load.
 *
 * Keys, their order, the conditions that print them and their number formats
 * are a stable interface: the startup checks in startup.c, the apps and the
 * diagnostic tools match exact strings. Add new keys at the end.
 */
#include "card.h"

/* For fields the HDMI worker updates concurrently. */
#define READ_ONCE(x) __atomic_load_n(&(x), __ATOMIC_RELAXED)

void gc573_print_hex(FILE *out, const unsigned char *bytes, size_t count)
{
	size_t i;

	for (i = 0; i < count; i++)
		fprintf(out, "%s%02x", i ? " " : "", bytes[i]);
}

static unsigned int hdmi_ready(struct gc573_card *card)
{
	return __atomic_load_n(&card->hdmi_ready, __ATOMIC_ACQUIRE);
}

void gc573_card_status(struct gc573_card *card, FILE *out)
{
	static const unsigned int access_offsets[] = GC573_ACCESS_OFFSETS;
	const char *stage = "pci-diagnostics-only";
	unsigned int i;

	if (card->options.capture_video)
		stage = "v4l2-capture";
	else if (card->options.capture_once || card->options.capture_video)
		stage = "fpga-single-frame";
	else if (card->options.output_receiver_video)
		stage = "receiver-video-output";
	else if (card->options.probe_receiver_video)
		stage = "receiver-video-format";
	else if (card->options.output_splitter_video)
		stage = "splitter-transmitter-video-output";
	else if (card->options.configure_splitter_video)
		stage = "splitter-transmitter-video-setup";
	else if (card->options.measure_splitter_video)
		stage = "splitter-transmitter-video-clock";
	else if (card->options.activate_splitter_port1)
		stage = "splitter-transmitter-activation-prefix";
	else if (card->options.enable_splitter_edid)
		stage = "splitter-edid-enable";
	else if (card->options.probe_splitter_edid)
		stage = "splitter-edid-memory-read";
	else if (card->options.request_splitter_hpd)
		stage = "splitter-input-hotplug";
	else if (card->options.probe_splitter_link)
		stage = "splitter-link-status";
	else if (card->options.initialize_splitter_ports ||
	    card->options.initialize_splitter_tx || card->options.finish_splitter_tx)
		stage = card->options.finish_splitter_tx ? "splitter-transmitter-startup-tail" :
			card->options.initialize_splitter_tx ? "splitter-transmitter-initialization" :
			"splitter-transmitter-ports03";
	else if (card->options.prepare_splitter_tx)
		stage = "splitter-transmitter-preparation";
	else if (card->options.finish_splitter_rx)
		stage = "splitter-receiver-startup-tail";
	else if (card->options.setup_splitter_rx)
		stage = "splitter-receiver-setup";
	else if (card->options.calibrate_splitter_rx)
		stage = "splitter-receiver-calibration";
	else if (card->options.configure_splitter_map)
		stage = "splitter-address-configuration";
	else if (card->options.program_splitter_timing)
		stage = "splitter-clock-timing";
	else if (card->options.probe_splitter_clock)
		stage = "splitter-reference-clock";
	else if (card->options.prepare_splitter)
		stage = "splitter-control-preparation";
	else if (card->options.start_splitter)
		stage = "splitter-startup-identification";
	else if (card->options.probe_splitter)
		stage = "splitter-identification";
	else if (card->options.start_input)
		stage = "receiver-input-startup";
	else if (card->options.configure_edid)
		stage = "receiver-edid-configuration";
	else if (card->options.probe_edid)
		stage = "receiver-edid-memory-read";
	else if (card->options.program_timing)
		stage = "receiver-clock-timing";
	else if (card->options.probe_clock)
		stage = "receiver-reference-clock";
	else if (card->options.calibrate_receiver)
		stage = "receiver-caof-calibration";
	else if (card->options.initialize_receiver)
		stage = "receiver-static-initialization";
	else if (card->options.probe_write)
		stage = "receiver-write-verification";
	else if (card->options.probe_signal)
		stage = "receiver-signal-status";
	else if (card->options.probe_receiver)
		stage = "receiver-startup-identification";
	else if (card->options.prepare_gpio)
		stage = "gpio-preparation";
	else if (card->options.probe_block)
		stage = "block-i2c-identification";
	else if (card->options.inspect_access)
		stage = "register-access-check";
	else if (card->options.probe_i2c)
		stage = "i2c-identification";
	fprintf(out,
		"stage=%s\nvideo_capture=%s\n"
		"initial_pci_command=0x%04x\nbar0_bytes=0x%x\n"
		"mmio_writes=%u\nsampled_registers=%u\n",
		stage, card->options.capture_video ? "v4l2-rgb24" : card->options.capture_once ? "experimental-single-frame" : "unimplemented",
		card->initial_command, GC573_BAR_BYTES, card->mmio_writes, card->options.read_count);
	for (i = 0; i < card->options.read_count; i++)
		fprintf(out, "bar0[0x%08x]=0x%08x\n",
				card->options.read_offsets[i], card->samples[i]);
	if (card->options.capture_video)
		fprintf(out, "hdmi_deferred=%u\nhdmi_ready=%u\nhdmi_phase=%u\nhdmi_waiting=%u\nhdmi_error=%d\nhdmi_polls=%u\nhdmi_tx_preserved=%u\n",
			!!card->options.hdmi_start_phase, hdmi_ready(card), READ_ONCE(card->hdmi.phase),
			READ_ONCE(card->hdmi.waiting), READ_ONCE(card->hdmi.error),
			READ_ONCE(card->hdmi.polls), READ_ONCE(card->hdmi.tx_preserved));
	if (card->options.capture_video && card->options.hdmi_start_phase) {
		const struct gc573_receiver_video_result *r = &card->hdmi.receiver_video;

		fprintf(out, "hdmi_receiver_phase=%u\nhdmi_receiver_width=%u\nhdmi_receiver_height=%u\n"
			"hdmi_receiver_reference_half_khz=%u\nhdmi_receiver_pixel_min_khz=%u\nhdmi_receiver_pixel_max_khz=%u\n"
			"hdmi_receiver_clock_samples=%u\nhdmi_receiver_measurement_restored=%u\nhdmi_receiver_writes=%u\n",
			READ_ONCE(r->phase), READ_ONCE(r->width), READ_ONCE(r->height),
			READ_ONCE(r->reference_half_khz), READ_ONCE(r->pixel_min_khz), READ_ONCE(r->pixel_max_khz),
			READ_ONCE(r->clock_samples), READ_ONCE(r->measurement_restored), READ_ONCE(r->writes_started));
	}
	if (card->options.capture_video)
		fprintf(out, "passthrough_startup_error=%d\npassthrough_startup_phase=%u\n"
			"passthrough_startup_sink=%u\npassthrough_startup_tx_status=0x%02x\n"
			"passthrough_startup_preserved=%u\npassthrough_startup_enabled=%u\n",
			card->passthrough_error, card->passthrough.phase, card->passthrough.sink_present,
			card->passthrough.tx_status, card->passthrough.preserved, card->passthrough.enabled);
	if (card->options.capture_once || card->options.capture_video)
		gc573_engine_status(card->capture, out);
	if (card->options.probe_receiver_video || card->options.output_receiver_video) {
		const struct gc573_receiver_video_result *r = &card->receiver_video;
		unsigned int j;

		fprintf(out, "receiver_video_error=%d\nreceiver_video_phase=%u\n"
			"receiver_video_transactions=%u\nreceiver_video_writes_started=%u\n"
			"receiver_video_last_reg=0x%02x\nreceiver_video_bank=%u\n"
			"receiver_video_bank_verified=%u\nreceiver_video_timing_samples=%u\n"
			"receiver_video_width=%u\nreceiver_video_height=%u\n"
			"receiver_video_htotal=%u\nreceiver_video_vtotal=%u\n"
			"receiver_video_interlaced=%u\nreceiver_video_complete=%u\n",
			card->receiver_video_error, r->phase, r->transactions, r->writes_started,
			r->last_reg, r->bank, r->bank_verified, r->timing_samples,
			r->width, r->height, r->htotal, r->vtotal, r->interlaced, r->complete);
		fprintf(out, "receiver_video_pixel_min_khz=%u\nreceiver_video_pixel_max_khz=%u\n"
			"receiver_video_steps_verified=%u\nreceiver_video_output_enabled=%u\n"
			"receiver_video_expected=0x%02x\nreceiver_video_observed=0x%02x\n",
			r->pixel_min_khz, r->pixel_max_khz, r->steps_verified, r->output_enabled,
			r->expected, r->observed);
		for (i = 0; i < r->clock_samples; i++)
			fprintf(out, "receiver_video_clock_count[%u]=%u\n", i, r->counts[i]);
		for (j = 0; j < r->timing_samples; j++)
			for (i = 0; i < 19; i++)
				fprintf(out, "receiver_video_timing%u_%02x=0x%02x\n",
					j, 0x98 + i, r->timing[j][i]);
		fputs("receiver_video_extra=", out);
		gc573_print_hex(out, r->extra, 4);
		fputs("\nreceiver_video_avi=", out);
		gc573_print_hex(out, r->avi, 5);
		fputs("\nreceiver_video_output=", out);
		gc573_print_hex(out, r->output, 7);
		fputs("\n", out);
	}
	if (card->options.measure_splitter_video || card->options.configure_splitter_video ||
	    card->options.output_splitter_video || card->options.activate_splitter_port1)
		fprintf(out, "splitter_tx_port=%u\n", card->options.splitter_tx_port);
	if (card->options.measure_splitter_video || card->options.configure_splitter_video ||
	    card->options.output_splitter_video) {
		const struct gc573_splitter_video_result *r = &card->splitter_video;

		fprintf(out, "splitter_video_error=%d\nsplitter_video_phase=%u\n"
			"splitter_video_prerequisite_error=%d\nsplitter_video_transactions=%u\n"
			"splitter_video_writes_started=%u\nsplitter_video_steps_verified=%u\n"
			"splitter_video_last_address=0x%02x\nsplitter_video_last_reg=0x%02x\n"
			"splitter_video_last_status=0x%08x\nsplitter_video_expected=0x%02x\n"
			"splitter_video_observed=0x%02x\nsplitter_video_reference_ticks=%u\n"
			"splitter_video_reference_khz=%u\nsplitter_video_initial_count=%u\n"
			"splitter_video_exponent=%u\nsplitter_video_samples=%u\n"
			"splitter_video_depth=%u\nsplitter_video_pixel_khz=%u\n"
			"splitter_video_link_khz=%u\nsplitter_video_rate_valid=%u\n"
			"splitter_video_complete=%u\n",
			card->splitter_video_error, r->phase, r->prerequisite_error, r->transactions,
			r->writes_started, r->steps_verified, r->last_address, r->last_reg, r->last.status,
			r->expected, r->observed, r->reference_ticks, r->reference_khz, r->initial_count,
			r->exponent, r->samples, r->depth, r->pixel_khz, r->link_khz, r->rate_valid,
			r->complete);
		fprintf(out, "splitter_video_irq_valid=0x%x\nsplitter_video_analog_complete=%u\n"
			"splitter_video_output_setup_complete=%u\n",
			r->irq_valid, r->analog_complete, r->output_setup_complete);
		if (card->options.output_splitter_video)
			fprintf(out, "splitter_video_bank=%u\nsplitter_video_bank_verified=%u\n"
				"splitter_video_format_valid=%u\nsplitter_video_avi_color=0x%02x\n"
				"splitter_video_rx_cf=0x%02x\nsplitter_video_rx13=0x%02x\n"
				"splitter_video_tx_status=0x%02x\nsplitter_video_output_enabled=%u\n",
				r->bank, r->bank_verified, r->format_valid, r->avi_color,
				r->rx_cf, r->rx13, r->tx_status, r->output_enabled);
		for (i = 0; i < 6; i++)
			if (r->irq_valid & (1U << i))
				fprintf(out, "splitter_video_irq%02x_before=0x%02x\n",
					0x10 + i, r->irq_before[i]);
		for (i = 0; i < r->samples; i++)
			fprintf(out, "splitter_video_count[%u]=%u\n", i,
				r->counts[i]);
	}
	if (card->options.probe_splitter_edid) {
		const struct gc573_splitter_edid_result *r = &card->splitter_edid;

		fprintf(out, "splitter_edid_error=%d\nsplitter_edid_phase=%u\n"
			"splitter_edid_prerequisite_error=%d\nsplitter_edid_transactions=%u\n"
			"splitter_edid_writes_started=%u\nsplitter_edid_control_valid=0x%x\n"
			"splitter_edid_mapping_verified=%u\nsplitter_edid_mapping_after=0x%02x\n"
			"splitter_edid_bytes_read=%u\nsplitter_edid_last_reg=0x%02x\n"
			"splitter_edid_last_status=0x%08x\nsplitter_edid_complete=%u\n"
			"splitter_edid_header_matches=%u\nsplitter_edid_checksum0=0x%02x\n"
			"splitter_edid_checksum1=0x%02x\n",
			card->splitter_edid_error, r->phase, r->prerequisite_error, r->transactions,
			r->writes_started, r->control_valid, r->mapping_verified, r->mapping_after,
			r->bytes_read, r->last_reg, r->last.status, r->complete, r->header_matches,
			r->checksum[0], r->checksum[1]);
		for (i = 0; i < GC573_SPLITTER_EDID_REGS; i++)
			if (r->control_valid & (1U << i))
				fprintf(out, "splitter_edid_reg%02x=0x%02x\n",
					gc573_splitter_edid_regs[i], r->control[i]);
		for (i = 0; i < r->bytes_read; i += 16) {
			fprintf(out, "splitter_edid[%02x]=", i);
			gc573_print_hex(out, &r->data[i],
					r->bytes_read - i < 16U ? r->bytes_read - i : 16U);
			fputs("\n", out);
		}
	}
	if (card->options.request_splitter_hpd || card->options.enable_splitter_edid ||
	    card->options.activate_splitter_port1) {
		const struct gc573_splitter_hpd_result *r = &card->splitter_hpd;

		fprintf(out, "splitter_hpd_error=%d\nsplitter_hpd_phase=%u\n"
			"splitter_hpd_prerequisite_error=%d\nsplitter_hpd_transactions=%u\n"
			"splitter_hpd_writes_started=%u\nsplitter_hpd_steps_completed=%u\n"
			"splitter_hpd_steps_verified=%u\nsplitter_hpd_last_address=0x%02x\n"
			"splitter_hpd_last_reg=0x%02x\nsplitter_hpd_last_status=0x%08x\n"
			"splitter_hpd_expected=0x%02x\nsplitter_hpd_observed=0x%02x\n"
			"splitter_hpd_bank=%u\nsplitter_hpd_bank_verified=%u\n"
			"splitter_hpd_sink_mask=0x%x\nsplitter_hpd_ab_valid=%u\n"
			"splitter_hpd_setup_complete=%u\nsplitter_hpd_samples=%u\n"
			"splitter_hpd_lock_seen=%u\n",
			card->splitter_hpd_error, r->phase, r->prerequisite_error, r->transactions,
			r->writes_started, r->steps_completed, r->steps_verified,
			r->last_address, r->last_reg, r->last.status, r->expected, r->observed,
			r->bank, r->bank_verified, r->sink_mask, r->ab_valid, r->setup_complete,
			r->samples, r->lock_seen);
		if (card->options.activate_splitter_port1 && r->c1_valid)
			fprintf(out, "splitter_tx%u_c1_readback=0x%02x\n",
				card->options.splitter_tx_port, r->c1_readback);
		if (r->ab_valid)
			fprintf(out, "splitter_hpd_ab_before=0x%02x\n",
				r->ab_before);
		if (card->options.enable_splitter_edid)
			fprintf(out, "splitter_ddc_configured=%u\nsplitter_ddc_checksum0=0x%02x\n"
				"splitter_ddc_checksum1=0x%02x\n",
				r->edid_configured, r->edid_checksum[0], r->edid_checksum[1]);
		for (i = 0; i < r->samples; i++)
			fprintf(out, "splitter_hpd_poll[%u]=%02x %02x\n",
				i, r->poll[i][0], r->poll[i][1]);
	}
	if (card->options.probe_splitter_link) {
		const struct gc573_splitter_link_result *r = &card->splitter_link;

		fprintf(out, "splitter_link_error=%d\nsplitter_link_phase=%u\n"
			"splitter_link_prerequisite_error=%d\nsplitter_link_transactions=%u\n"
			"splitter_link_last_address=0x%02x\nsplitter_link_last_reg=0x%02x\n"
			"splitter_link_last_status=0x%08x\nsplitter_link_mapping_verified=%u\n"
			"splitter_link_rx_identity_verified=%u\nsplitter_link_rx_valid=0x%x\n"
			"splitter_link_tx_valid=0x%x\nsplitter_link_irq_valid=0x%x\n"
			"splitter_link_banks_verified=0x%x\nsplitter_link_complete=%u\n",
			card->splitter_link_error, r->phase, r->prerequisite_error, r->transactions,
			r->last_address, r->last_reg, r->last.status, r->mapping_verified,
			r->rx_identity_verified, r->rx_valid, r->tx_valid, r->irq_valid,
			r->banks_verified, r->complete);
		if (r->irq_valid & 1)
			fprintf(out, "splitter_link_sw05_before=0x%02x\n",
				r->irq_before);
		if (r->irq_valid & 2)
			fprintf(out, "splitter_link_sw05_after=0x%02x\n",
				r->irq_after);
		for (i = 0; i < GC573_SPLITTER_LINK_REGS; i++)
			if (r->rx_valid & (1U << i))
				fprintf(out, "splitter_link_rx%02x=0x%02x\n",
					gc573_splitter_link_regs[i], r->rx[i]);
		for (i = 0; i < 4; i++)
			if (r->tx_valid & (1U << i))
				fprintf(out, "splitter_link_tx%u_reg03=0x%02x\n",
					i, r->tx[i]);
	}
	if (card->options.start_splitter) {
		const struct gc573_splitter_start_result *r = &card->splitter_start;

		fprintf(out, "splitter_start_preflight_complete=%u\n"
			"splitter_start_resumed=%u\nsplitter_start_gpio_settle_changed=0x%08x\n"
			"splitter_start_gpio_before=0x%08x\nsplitter_start_gpio_after=0x%08x\n"
			"splitter_start_status_before=0x%08x\nsplitter_start_status_after_valid=%u\n"
			"splitter_start_writes_started=%u\nsplitter_start_steps_completed=%u\n"
			"splitter_start_complete=%u\n",
			r->preflight_complete, r->resumed, r->gpio_settle_changed,
			r->gpio_before, r->gpio_after, r->status_before,
			r->status_after_valid, r->writes_started,
			r->steps_completed, r->complete);
		if (r->status_after_valid)
			fprintf(out, "splitter_start_status_after=0x%08x\n",
					r->status_after);
		for (i = 0; i < r->writes_started; i++)
			fprintf(out, "splitter_start_gpio[%u]=0x%08x\n",
					i, r->gpio_steps[i]);
	}
	if (card->options.prepare_splitter) {
		const struct gc573_splitter_prepare_result *r = &card->splitter_prepare;

		fprintf(out, "splitter_prepare_error=%d\nsplitter_prepare_phase=%u\n"
			"splitter_prepare_prerequisite_error=%d\nsplitter_prepare_preflight_complete=%u\n"
			"splitter_prepare_transactions=%u\nsplitter_prepare_writes_started=%u\n"
			"splitter_prepare_bank=%u\nsplitter_prepare_bank_verified=%u\n"
			"splitter_prepare_last_reg=0x%02x\nsplitter_prepare_last_status=0x%08x\n"
			"splitter_prepare_expected=0x%02x\nsplitter_prepare_observed=0x%02x\n"
			"splitter_engine_valid=%u\nsplitter_engine_before=0x%02x\n"
			"splitter_engine_status=0x%02x\nsplitter_engine_recovery_used=%u\n"
			"splitter_engine_poll_samples=%u\nsplitter_engine_ready=%u\n"
			"splitter_prepare_complete=%u\n",
			card->splitter_prepare_error, r->phase, r->prerequisite_error,
			r->preflight_complete, r->transactions, r->writes_started,
			r->bank, r->bank_verified, r->last_reg, r->last.status,
			r->expected, r->observed, r->engine_valid, r->engine_before,
			r->engine_status, r->recovery_used, r->poll_samples, r->ready, r->complete);
	}
	if (card->options.initialize_splitter_ports ||
	    card->options.initialize_splitter_tx || card->options.finish_splitter_tx) {
		const struct gc573_splitter_ports_result *r = &card->splitter_ports;
		static const unsigned char regs[] = { 3, 1, 0x84, 0x86, 0x88 };
		static const unsigned char order[] = { 0, 3, 1, 2 };
		unsigned int j;

		fprintf(out, "splitter_ports_error=%d\nsplitter_ports_phase=%u\n"
			"splitter_ports_prerequisite_error=%d\nsplitter_ports_transactions=%u\n"
			"splitter_ports_writes_started=%u\nsplitter_ports_steps_completed=%u\n"
			"splitter_ports_steps_verified=%u\nsplitter_ports_current_port=%u\n"
			"splitter_ports_last_address=0x%02x\nsplitter_ports_last_reg=0x%02x\n"
			"splitter_ports_last_status=0x%08x\nsplitter_ports_last_started=%u\n"
			"splitter_ports_expected=0x%02x\nsplitter_ports_observed=0x%02x\n"
			"splitter_ports_mapping_verified=%u\nsplitter_ports_completed_mask=0x%x\n"
			"splitter_ports_no_sink_mask=0x%x\nsplitter_ports_bank_verified=%u\n"
			"splitter_ports_control_bank_verified=%u\nsplitter_ports_status_valid=0x%x\n"
			"splitter_ports_complete=%u\nsplitter_tx_complete=%u\nsplitter_tx_phase=%u\n",
			card->splitter_ports_error, r->phase, r->prerequisite_error, r->transactions,
			r->writes_started, r->steps_completed, r->steps_verified, r->port,
			r->last_address, r->last_reg, r->last.status, r->last.started,
			r->expected, r->observed, r->mapping_verified, r->ports_complete,
			r->no_sink_mask, r->bank_verified, r->control_bank_verified,
			r->status_valid, r->complete, card->splitter_tx.complete, card->splitter_tx.phase);
		fprintf(out, "splitter_ports_common_enabled=%u\n"
			"splitter_ports_tail_complete=%u\n", r->common_enabled, r->tail_complete);
		for (i = 0; i < ((card->options.initialize_splitter_tx || card->options.finish_splitter_tx) ? 4 : 2); i++) {
			fprintf(out, "splitter_ports_port%u_sink_valid=0x%x\n"
				"splitter_ports_port%u_snapshot_valid=0x%x\n",
				order[i], r->sink_valid[i], order[i], r->snapshot_valid[i]);
			for (j = 0; j < 2; j++)
				if (r->sink_valid[i] & (1U << j))
					fprintf(out, "splitter_ports_during%u_port%u_reg03=0x%02x\n",
						order[i], j + 1, r->sink[i][j]);
			for (j = 0; j < 5; j++)
				if (r->snapshot_valid[i] & (1U << j))
					fprintf(out, "splitter_ports_port%u_reg%02x=0x%02x\n",
						order[i], regs[j], r->snapshot[i][j]);
		}
		if (r->status_valid & 1)
			fprintf(out, "splitter_rx_reg13=0x%02x\n", r->status[0]);
		if (r->status_valid & 2)
			fprintf(out, "splitter_rx_reg19=0x%02x\n", r->status[1]);
	}
	if (card->options.prepare_splitter_tx) {
		const struct gc573_splitter_tx_result *r = &card->splitter_tx;
		static const unsigned char regs[] = { 0x03, 0x01, 0x84, 0x86, 0x88 };
		unsigned int j;

		fprintf(out, "splitter_tx_error=%d\nsplitter_tx_phase=%u\n"
			"splitter_tx_prerequisite_error=%d\nsplitter_tx_transactions=%u\n"
			"splitter_tx_writes_started=%u\nsplitter_tx_steps_verified=%u\n"
			"splitter_tx_common_mapping_verified=%u\nsplitter_tx_mapping_valid=0x%x\n"
			"splitter_tx_reset_complete=%u\nsplitter_tx_bank_verified=%u\n"
			"splitter_tx_control_bank_verified=%u\nsplitter_tx_last_address=0x%02x\n"
			"splitter_tx_last_reg=0x%02x\nsplitter_tx_last_status=0x%08x\n"
			"splitter_tx_last_started=%u\nsplitter_tx_completion_armed=%u\n"
			"splitter_tx_expected=0x%02x\nsplitter_tx_observed=0x%02x\n"
			"splitter_tx_status_valid=0x%x\nsplitter_tx_complete=%u\n"
			"splitter_finish_complete=%u\nsplitter_finish_phase=%u\n",
			card->splitter_tx_error, r->phase, r->prerequisite_error,
			r->transactions, r->writes_started, r->steps_verified,
			r->common_mapping_verified, r->mapping_valid, r->reset_complete,
			r->bank_verified, r->control_bank_verified, r->last_address, r->last_reg,
			r->last.status, r->last.started, r->last.completion_armed,
			r->expected, r->observed, r->status_valid, r->complete,
			card->splitter_finish.complete, card->splitter_finish.phase);
		for (i = 0; i < 4; i++) {
			if (r->mapping_valid & (1U << i))
				fprintf(out, "splitter_tx_mapping[%u]=0x%02x\n",
						i, r->mapping[i]);
			fprintf(out, "splitter_tx_port%u_valid=0x%x\n",
					i, r->port_valid[i]);
			for (j = 0; j < 5; j++)
				if (r->port_valid[i] & (1U << j))
					fprintf(out, "splitter_tx_port%u_reg%02x=0x%02x\n",
						i, regs[j], r->ports[i][j]);
		}
		if (r->status_valid & 1)
			fprintf(out, "splitter_rx_reg13=0x%02x\n", r->status[0]);
		if (r->status_valid & 2)
			fprintf(out, "splitter_rx_reg19=0x%02x\n", r->status[1]);
	}
	if (card->options.finish_splitter_rx) {
		const struct gc573_splitter_finish_result *r = &card->splitter_finish;

		fprintf(out, "splitter_finish_error=%d\nsplitter_finish_phase=%u\n"
			"splitter_finish_prerequisite_error=%d\nsplitter_finish_transactions=%u\n"
			"splitter_finish_writes_started=%u\nsplitter_finish_steps_completed=%u\n"
			"splitter_finish_steps_verified=%u\nsplitter_finish_bank=%u\n"
			"splitter_finish_bank_verified=%u\nsplitter_finish_control_bank_verified=%u\n"
			"splitter_finish_last_address=0x%02x\nsplitter_finish_last_reg=0x%02x\n"
			"splitter_finish_last_status=0x%08x\nsplitter_finish_last_started=%u\n"
			"splitter_finish_completion_armed=%u\nsplitter_finish_expected=0x%02x\n"
			"splitter_finish_observed=0x%02x\nsplitter_finish_ab_valid=%u\n"
			"splitter_finish_ab_before=0x%02x\nsplitter_finish_ab_ca_branch=%u\n"
			"splitter_finish_status_valid=0x%x\nsplitter_finish_complete=%u\n"
			"splitter_setup_complete=%u\nsplitter_setup_phase=%u\n"
			"splitter_cal_complete=%u\nsplitter_clock_khz=%u\n",
			card->splitter_finish_error, r->phase, r->prerequisite_error,
			r->transactions, r->writes_started, r->steps_completed, r->steps_verified,
			r->bank, r->bank_verified, r->control_bank_verified, r->last_address,
			r->last_reg, r->last.status, r->last.started, r->last.completion_armed,
			r->expected, r->observed, r->ab_valid, r->ab_before, r->ab_ca_branch,
			r->status_valid, r->complete, card->splitter_setup.complete,
			card->splitter_setup.phase, card->splitter_cal.complete,
			card->splitter_clock.khz);
		if (r->status_valid & 1)
			fprintf(out, "splitter_rx_reg13=0x%02x\n", r->status[0]);
		if (r->status_valid & 2)
			fprintf(out, "splitter_rx_reg19=0x%02x\n", r->status[1]);
	}
	if (card->options.setup_splitter_rx) {
		const struct gc573_splitter_setup_result *r = &card->splitter_setup;

		fprintf(out, "splitter_setup_error=%d\nsplitter_setup_phase=%u\n"
			"splitter_setup_prerequisite_error=%d\nsplitter_setup_transactions=%u\n"
			"splitter_setup_writes_started=%u\nsplitter_setup_steps_completed=%u\n"
			"splitter_setup_steps_verified=%u\nsplitter_setup_last_step=%u\n"
			"splitter_setup_bank=%u\nsplitter_setup_bank_verified=%u\n"
			"splitter_setup_last_reg=0x%02x\nsplitter_setup_last_status=0x%08x\n"
			"splitter_setup_last_started=%u\nsplitter_setup_completion_armed=%u\n"
			"splitter_setup_expected=0x%02x\nsplitter_setup_observed=0x%02x\n"
			"splitter_setup_complete=%u\nsplitter_cal_complete=%u\n"
			"splitter_cal_phase=%u\nsplitter_cal_flags=0x%02x\n"
			"splitter_cal_cleanup_complete=%u\nsplitter_cal_poll_samples=%u\n"
			"splitter_clock_khz=%u\n",
			card->splitter_setup_error, r->phase, r->prerequisite_error,
			r->transactions, r->writes_started, r->steps_completed, r->steps_verified,
			r->last_step, r->bank, r->bank_verified, r->last_reg, r->last.status,
			r->last.started, r->last.completion_armed, r->expected, r->observed,
			r->complete, card->splitter_cal.complete, card->splitter_cal.phase,
			card->splitter_cal.flags, card->splitter_cal.cleanup_complete,
			card->splitter_cal.poll_samples, card->splitter_clock.khz);
		if (card->splitter_map.rx_valid & 2) {
			fputs("splitter_rx_id=", out);
			gc573_print_hex(out, card->splitter_map.rx_id, 4);
			fputs("\n", out);
		}
	}
	if (card->options.calibrate_splitter_rx) {
		const struct gc573_splitter_cal_result *r = &card->splitter_cal;

		fprintf(out, "splitter_cal_error=%d\nsplitter_cal_phase=%u\n"
			"splitter_cal_prerequisite_error=%d\nsplitter_cal_transactions=%u\n"
			"splitter_cal_writes_started=%u\nsplitter_cal_steps_completed=%u\n"
			"splitter_cal_preflight_complete=%u\nsplitter_cal_reset_complete=%u\n"
			"splitter_cal_bank=%u\nsplitter_cal_bank_verified=%u\n"
			"splitter_cal_last_reg=0x%02x\nsplitter_cal_last_value=0x%02x\n"
			"splitter_cal_last_status=0x%08x\nsplitter_cal_last_started=%u\n"
			"splitter_cal_flags_valid=0x%x\nsplitter_cal_initial_flags=0x%02x\n"
			"splitter_cal_flags=0x%02x\nsplitter_cal_poll_samples=%u\n"
			"splitter_cal_completion_seen=%u\nsplitter_cal_poll_error=%d\n"
			"splitter_cal_values_valid=0x%x\nsplitter_cal_cleanup_complete=%u\n"
			"splitter_cal_complete=%u\nsplitter_map_complete=%u\n"
			"splitter_map_phase=%u\nsplitter_clock_khz=%u\n",
			card->splitter_cal_error, r->phase, r->prerequisite_error, r->transactions,
			r->writes_started, r->steps_completed, r->preflight_complete,
			r->reset_complete, r->bank, r->bank_verified, r->last_reg, r->last_value,
			r->last.status, r->last.started, r->flags_valid, r->initial_flags,
			r->flags, r->poll_samples, r->completion_seen, r->poll_error,
			r->values_valid, r->cleanup_complete, r->complete,
			card->splitter_map.complete, card->splitter_map.phase,
			card->splitter_clock.khz);
		if (card->splitter_map.rx_valid & 2) {
			fputs("splitter_rx_id=", out);
			gc573_print_hex(out, card->splitter_map.rx_id, 4);
			fputs("\n", out);
		}
		for (i = 0; i < 3; i++)
			if (r->values_valid & (1U << i))
				fprintf(out, "splitter_cal_result[%u]=0x%02x\n",
						i, r->values[i]);
	}
	if (card->options.configure_splitter_map) {
		const struct gc573_splitter_map_result *r = &card->splitter_map;

		fprintf(out, "splitter_map_error=%d\nsplitter_map_phase=%u\n"
			"splitter_map_timing_error=%d\nsplitter_map_transactions=%u\n"
			"splitter_map_writes_started=%u\nsplitter_map_steps_verified=%u\n"
			"splitter_map_tx_mapping_verified=%u\nsplitter_map_rx_mapping_verified=%u\n"
			"splitter_map_bank_verified=%u\nsplitter_map_last_address=0x%02x\n"
			"splitter_map_last_reg=0x%02x\nsplitter_map_last_status=0x%08x\n"
			"splitter_map_last_started=%u\nsplitter_map_completion_armed=%u\n"
			"splitter_map_expected=0x%02x\nsplitter_map_observed=0x%02x\n"
			"splitter_map_before_valid=0x%x\nsplitter_map_after_valid=0x%x\n"
			"splitter_map_complete=%u\nsplitter_rx_valid=0x%x\n"
			"splitter_rx_bank_verified=%u\nsplitter_timing_complete=%u\n"
			"splitter_clock_khz=%u\n",
			card->splitter_map_error, r->phase, r->timing_error, r->transactions,
			r->writes_started, r->steps_verified, r->tx_mapping_verified,
			r->rx_mapping_verified, r->bank_verified, r->last_address, r->last_reg,
			r->last.status, r->last.started, r->last.completion_armed,
			r->expected, r->observed, r->before_valid, r->after_valid, r->complete,
			r->rx_valid, r->rx_bank_verified, card->splitter_timing.complete,
			card->splitter_clock.khz);
		for (i = 0; i < 5; i++) {
			if (r->before_valid & (1U << i))
				fprintf(out, "splitter_map_before[%u]=0x%02x\n",
						i, r->before[i]);
			if (r->after_valid & (1U << i))
				fprintf(out, "splitter_map_after[%u]=0x%02x\n",
						i, r->after[i]);
		}
		if (r->rx_valid & 1)
			fprintf(out, "splitter_rx_bank=0x%02x\n", r->rx_bank);
		if (r->rx_valid & 2) {
			fputs("splitter_rx_id=", out);
			gc573_print_hex(out, r->rx_id, 4);
			fputs("\n", out);
		}
		if (r->rx_valid & 4) {
			fputs("splitter_rx_reg22_24=", out);
			gc573_print_hex(out, r->rx_reset, 3);
			fputs("\n", out);
		}
		if (r->rx_valid & 8)
			fprintf(out, "splitter_rx_regc5=0x%02x\n", r->rx_c5);
	}
	if (card->options.program_splitter_timing) {
		const struct gc573_splitter_timing_result *r = &card->splitter_timing;

		fprintf(out, "splitter_timing_error=%d\nsplitter_timing_phase=%u\n"
			"splitter_timing_clock_error=%d\nsplitter_timing_transactions=%u\n"
			"splitter_timing_writes_started=%u\nsplitter_timing_steps_verified=%u\n"
			"splitter_timing_mapping_verified=%u\nsplitter_timing_bank_verified=%u\n"
			"splitter_timing_last_address=0x%02x\nsplitter_timing_last_reg=0x%02x\n"
			"splitter_timing_last_status=0x%08x\nsplitter_timing_expected=0x%02x\n"
			"splitter_timing_observed=0x%02x\nsplitter_timing_ticks=%u\n"
			"splitter_timing_targets=",
			card->splitter_timing_error, r->phase, r->clock_error, r->transactions,
			r->writes_started, r->steps_verified, r->mapping_verified, r->bank_verified,
			r->last_address, r->last_reg, r->last.status, r->expected, r->observed,
			r->values.ticks);
		gc573_print_hex(out, r->values.bytes, 5);
		fprintf(out, "\nsplitter_timing_before_valid=0x%x\n"
			"splitter_timing_after_valid=0x%x\nsplitter_timing_complete=%u\n",
			r->before_valid, r->after_valid, r->complete);
		for (i = 0; i < 5; i++) {
			if (r->before_valid & (1U << i))
				fprintf(out, "splitter_timing_before[%u]=0x%02x\n",
						i, r->before[i]);
			if (r->after_valid & (1U << i))
				fprintf(out, "splitter_timing_after[%u]=0x%02x\n",
						i, r->after[i]);
		}
	}
	if (card->options.probe_splitter_clock || card->options.program_splitter_timing) {
		const struct gc573_splitter_clock_result *r = &card->splitter_clock;
		const struct gc573_splitter_prepare_result *op = &r->ops;

		fprintf(out, "splitter_clock_error=%d\nsplitter_clock_phase=%u\n"
			"splitter_clock_prerequisite_error=%d\nsplitter_clock_preflight_complete=%u\n"
			"splitter_clock_transactions=%u\nsplitter_clock_writes_started=%u\n"
			"splitter_clock_bank=%u\nsplitter_clock_bank_verified=%u\n"
			"splitter_clock_last_reg=0x%02x\nsplitter_clock_last_status=0x%08x\n"
			"splitter_clock_data_valid=0x%x\nsplitter_clock_selector_base=0x%x\n"
			"splitter_clock_raw=%u\nsplitter_clock_khz=%u\nsplitter_clock_valid=%u\n"
			"splitter_clock_measurement_error=%d\nsplitter_clock_cleanup_complete=%u\n"
			"splitter_clock_complete=%u\n",
			card->splitter_clock_error, op->phase, op->prerequisite_error,
			op->preflight_complete, op->transactions, op->writes_started,
			op->bank, op->bank_verified, op->last_reg, op->last.status,
			r->data_valid, r->selector_base,
			r->raw, r->khz, r->valid, r->measurement_error,
			r->cleanup_complete, op->complete);
		for (i = 0; i < 4; i++)
			if (r->data_valid & (1U << i))
				fprintf(out, "splitter_clock_word%u=0x%04x\n",
						i, r->words[i]);
	}
	if (card->options.probe_splitter || card->options.start_splitter ||
	    card->options.prepare_splitter || card->options.probe_splitter_clock ||
	    card->options.program_splitter_timing || card->options.configure_splitter_map ||
	    card->options.calibrate_splitter_rx || card->options.setup_splitter_rx ||
	    card->options.finish_splitter_rx || card->options.prepare_splitter_tx ||
	    card->options.initialize_splitter_ports ||
	    card->options.initialize_splitter_tx || card->options.finish_splitter_tx ||
	    card->options.probe_splitter_link || card->options.request_splitter_hpd ||
	    card->options.probe_splitter_edid || card->options.enable_splitter_edid ||
	    card->options.activate_splitter_port1 || card->options.measure_splitter_video ||
	    card->options.configure_splitter_video ||
	    card->options.output_splitter_video) {
		const struct gc573_splitter_result *r = &card->splitter;

		fprintf(out, "splitter_error=%d\nsplitter_i2c_address=0x2c\n"
			"splitter_gpio=0x%08x\nsplitter_transactions=%u\n"
			"splitter_last_subaddr=0x%02x\nsplitter_bank_valid=%u\n"
			"splitter_id_valid=%u\nsplitter_id_matches=%u\n"
			"splitter_initial_status=0x%08x\nsplitter_prepared_status=0x%08x\n"
			"splitter_started=%u\nsplitter_completion_armed=%u\n"
			"splitter_status=0x%08x\nsplitter_cleanup_status=0x%08x\n"
			"splitter_fifo_bytes=%u\n",
			card->splitter_error, r->gpio, r->transactions, r->last_subaddr,
			r->bank_valid, r->id_valid, r->id_matches, r->last.initial_status,
			r->last.prepared_status, r->last.started, r->last.completion_armed,
			r->last.status, r->last.cleanup_status, r->last.bytes_read);
		if (r->bank_valid)
			fprintf(out, "splitter_bank=0x%02x\n", r->bank);
		if (r->id_valid) {
			fputs("splitter_id=", out);
			gc573_print_hex(out, r->id, 4);
			fputs("\n", out);
		}
	}
	if (card->options.prepare_gpio) {
		fprintf(out, "gpio_prepare_error=%d\ngpio_fpga_id=0x%08x\ngpio_board_id=0x%08x\n"
			"gpio_before=0x%08x\ngpio_after=0x%08x\ngpio_changed=%u\n"
			"gpio_status_before=0x%08x\ngpio_status_100ms=0x%08x\n"
			"gpio_status_2000ms=0x%08x\ngpio_status_samples=%u\n"
			"gpio_irq_enable=0x%08x\ngpio_irq_before=0x%08x\ngpio_irq_after=0x%08x\n",
			card->gpio_error, card->gpio.fpga_id, card->gpio.board_id,
			card->gpio.before, card->gpio.after, card->gpio.changed,
			card->gpio.status_before, card->gpio.status_100ms,
			card->gpio.status_2000ms, card->gpio.samples,
			card->gpio.irq_enable, card->gpio.irq_before, card->gpio.irq_after);
	}
	if (card->options.inspect_access) {
		for (i = 0; i < sizeof(access_offsets) / sizeof(access_offsets[0]); i++)
			fprintf(out, "access[0x%04x]: byte=0x%02x dword=0x%08x\n",
				access_offsets[i], card->access_byte[i], card->access_word[i]);
	}
	if (card->options.probe_i2c) {
		fprintf(out, "i2c_address=0x48\ni2c_error=%d\ni2c_stop_error=%d\n"
			"i2c_initial_control=0x%02x\ni2c_initial_status=0x%02x\n"
			"i2c_last_status=0x%02x\ni2c_bytes_read=%u\n",
			card->i2c_error, card->i2c.stop_error,
			card->i2c.initial_control, card->i2c.initial_status,
			card->i2c.status, card->i2c.bytes_read);
		for (i = 0; i < card->i2c.bytes_read; i++)
			fprintf(out, "receiver_reg[%u]=0x%02x\n",
					i, card->i2c.id[i]);
	}
	if (card->options.probe_write) {
		const struct gc573_write_test_result *test = &card->write_test;

		fprintf(out, "write_test_error=%d\nwrite_started=%u\nwrite_prepared_status=0x%08x\n"
			"write_status=0x%08x\nwrite_completion_armed=%u\n"
			"verify_started=%u\nverify_status=0x%08x\n"
			"verify_bytes=%u\nbank_verified=%u\n",
			card->write_test_error, test->write.started, test->write.prepared_status,
			test->write.status, test->write.completion_armed,
			test->verify.started, test->verify.status,
			test->verify.bytes_read, test->bank_verified);
	}
	if (card->options.initialize_receiver) {
		const struct gc573_init_result *init = &card->init;

		fprintf(out, "init_error=%d\ninit_preflight_complete=%u\ninit_steps_completed=%u\n"
			"init_writes_started=%u\ninit_last_step=%u\ninit_last_bank=%u\n"
			"init_last_reg=0x%02x\ninit_last_value=0x%02x\n"
			"init_last_status=0x%08x\ninit_bank_verified=%u\n"
			"init_table_complete=%u\ninit_post_attempted=%u\n"
			"signal_phase=%s\n",
			card->init_error, init->preflight_complete, init->steps_completed,
			init->writes_started, init->last_step, init->last_bank,
			init->last_reg, init->last_value, init->last.status,
			init->bank_verified, init->table_complete, init->post_attempted,
			init->post_attempted ? "after-table" : "before-table");
	}
	if (card->options.calibrate_receiver) {
		const struct gc573_cal_result *cal = &card->cal;

		fprintf(out, "cal_error=%d\ncal_phase=%u\ncal_preflight_complete=%u\n"
			"cal_steps=%u\ncal_writes_started=%u\ncal_bank=%u\ncal_bank_verified=%u\n"
			"cal_last_reg=0x%02x\ncal_last_value=0x%02x\ncal_last_status=0x%08x\n"
			"cal_poll_samples=%u\ncal_completion_seen=%u\ncal_poll_error=%d\n"
			"cal_cleanup_complete=%u\ncal_flags_valid=0x%x\ncal_results_valid=0x%x\n"
			"signal_phase=%s\n",
			card->cal_error, cal->phase, cal->preflight_complete,
			cal->steps, cal->writes_started, cal->bank, cal->bank_verified,
			cal->last_reg, cal->last_value, cal->last.status,
			cal->poll_samples, cal->completion_seen, cal->poll_error,
			cal->cleanup_complete, cal->flags_valid, cal->results_valid,
			cal->post_attempted ? "after-calibration" : "before-calibration");
		for (i = 0; i < 2; i++) {
			if (cal->flags_valid & (1U << i))
				fprintf(out, "cal_initial_flags%u=0x%02x\n",
						i, cal->initial_flags[i]);
			if (cal->flags_valid & (1U << (i + 2)))
				fprintf(out, "cal_flags%u=0x%02x\n",
						i, cal->flags[i]);
			if (cal->results_valid & (1U << i))
				fprintf(out, "cal_port%u_reg59=0x%02x\ncal_port%u_reg5a=0x%02x\n"
					"cal_port%u_reg59_repeat=0x%02x\n",
					i, cal->values[i][0], i, cal->values[i][1],
					i, cal->values[i][2]);
		}
	}
	if (card->options.start_input) {
		const struct gc573_input_result *r = &card->input;

		fprintf(out, "input_error=%d\ninput_phase=%u\ninput_prerequisite_error=%d\n"
			"input_bank=%u\ninput_bank_verified=%u\ninput_writes_started=%u\n"
			"input_steps_completed=%u\ninput_last_reg=0x%02x\n"
			"input_last_status=0x%08x\ninput_expected=0x%02x\ninput_observed=0x%02x\n"
			"input_setup_complete=%u\ninput_hpd_written=%u\ninput_hpd_verified=%u\n"
			"input_gpio_before=0x%08x\ninput_gpio_after=0x%08x\n"
			"input_samples=%u\ninput_lock_seen=%u\nddc_complete=%u\nsignal_phase=%s\n",
			card->input_error, r->phase, r->prerequisite_error, r->bank,
			r->bank_verified, r->writes_started, r->steps_completed, r->last_reg,
			r->last.status, r->expected, r->observed, r->setup_complete,
			r->hpd_written, r->hpd_verified, r->gpio_before, r->gpio_after,
			r->samples, r->lock_seen, card->ddc.complete,
			r->post_attempted ? "after-input-startup" :
			(card->ddc.post_attempted ? "after-edid-configuration" :
			 (card->edid.post_attempted ? "after-edid-read" :
			  (card->timing.post_attempted ? "after-timing" :
			   (card->clock.post_attempted ? "after-clock-read" : "before-clock-read")))));
		for (i = 0; i < r->samples; i++)
			fprintf(out, "input_poll[%u]=%02x %02x\n",
					i, r->poll[i][0], r->poll[i][1]);
	}
	if (card->options.configure_edid) {
		const struct gc573_ddc_result *d = &card->ddc;
		unsigned int j;

		fprintf(out, "ddc_error=%d\nddc_phase=%u\nddc_prerequisite_error=%d\n"
			"ddc_bank=%u\nddc_bank_verified=%u\nddc_writes_started=%u\n"
			"ddc_steps_completed=%u\nddc_last_reg=0x%02x\nddc_last_status=0x%08x\n"
			"ddc_expected=0x%02x\nddc_observed=0x%02x\nddc_gpio=0x%08x\n"
			"ddc_before_valid=0x%x\nddc_after_valid=0x%x\nddc_complete=%u\n"
			"ddc_physical_offset=0x%02x\nddc_base_checksum=0x%02x\n"
			"ddc_port0_checksum=0x%02x\nddc_port1_checksum=0x%02x\n"
			"signal_phase=%s\n",
			card->ddc_error, d->phase, d->prerequisite_error,
			d->bank, d->bank_verified, d->writes_started, d->steps_completed,
			d->last_reg, d->last.status, d->expected, d->observed, d->gpio,
			d->before_valid, d->after_valid, d->complete, d->plan.physical_offset,
			d->plan.base_checksum, d->plan.extension_checksum[0],
			d->plan.extension_checksum[1],
			d->post_attempted ? "after-edid-configuration" :
			(card->edid.post_attempted ? "after-edid-read" :
			 (card->timing.post_attempted ? "after-timing" :
			  (card->clock.post_attempted ? "after-clock-read" : "before-clock-read"))));
		for (i = 0; i < 2; i++)
			for (j = 0; j < 6; j++) {
				if (d->before_valid & (1U << i))
					fprintf(out, "ddc_before_port%u_reg%02x=0x%02x\n",
						i, 0xc5 + j, d->before[i][j]);
				if (d->after_valid & (1U << i))
					fprintf(out, "ddc_after_port%u_reg%02x=0x%02x\n",
						i, 0xc5 + j, d->after[i][j]);
			}
	}
	if (card->options.probe_edid) {
		const struct gc573_edid_result *e = &card->edid;
		unsigned int j;

		fprintf(out, "edid_error=%d\nedid_phase=%u\nedid_prerequisite_error=%d\n"
			"timing_complete=%u\nclock_khz=%u\n"
			"edid_mapping_written=%u\nedid_mapping_verified=%u\n"
			"edid_mapping_before=0x%02x\nedid_mapping_after=0x%02x\n"
			"edid_i2c_address=0x54\nedid_bytes_read=%u\nedid_complete=%u\n"
			"edid_last_offset=0x%02x\nedid_last_status=0x%08x\n"
			"edid_last_started=%u\nedid_completion_armed=%u\nsignal_phase=%s\n",
			card->edid_error, e->phase, e->prerequisite_error,
			card->timing.complete, card->clock.khz,
			e->mapping_written, e->mapping_verified, e->mapping_before,
			e->mapping_after, e->bytes_read, e->complete, e->last_offset,
			e->last.status, e->last.started, e->last.completion_armed,
			e->post_attempted ? "after-edid-read" :
			(card->timing.post_attempted ? "after-timing" :
			 (card->clock.post_attempted ? "after-clock-read" : "before-clock-read")));
		if (e->complete)
			fprintf(out, "edid_header_matches=%u\nedid_checksum0=0x%02x\n"
				"edid_checksum1=0x%02x\nedid_extensions=%u\n",
				e->header_matches, e->checksum[0], e->checksum[1], e->data[126]);
		for (i = 0; i < e->bytes_read; i += 16) {
			fprintf(out, "edid[0x%02x]=", i);
			for (j = i; j < i + 16 && j < e->bytes_read; j++)
				fprintf(out, "%s%02x", j == i ? "" : " ",
						e->data[j]);
			fprintf(out, "\n");
		}
	}
	if (card->options.program_timing) {
		const struct gc573_timing_result *t = &card->timing;

		fprintf(out, "timing_error=%d\ntiming_phase=%u\ntiming_bank=%u\n"
			"timing_bank_verified=%u\ntiming_writes_started=%u\n"
			"timing_steps_verified=%u\ntiming_last_reg=0x%02x\n"
			"timing_last_status=0x%08x\ntiming_expected=0x%02x\n"
			"timing_observed=0x%02x\ntiming_complete=%u\n"
			"timing_half_khz=%u\ntiming_adjusted_khz=%u\n"
			"timing_target_reg91=0x%02x\ntiming_target_reg92=0x%02x\n"
			"timing_target_regfd=0x%02x\ntiming_target_reg45=0x%02x\n"
			"timing_target_reg44=0x%02x\ntiming_target_reg46=0x%02x\n"
			"timing_target_reg47=0x%02x\n",
			card->timing_error, t->phase, t->bank, t->bank_verified,
			t->writes_started, t->steps_verified, t->last_reg, t->last.status,
			t->expected, t->observed, t->complete,
			t->values.half_khz, t->values.adjusted_khz,
			t->values.reg91, t->values.reg92, t->values.regfd, t->values.reg45,
			t->values.reg44, t->values.reg46, t->values.reg47);
	}
	if (card->options.probe_clock || card->options.program_timing) {
		const struct gc573_clock_result *clock = &card->clock;

		fprintf(out, "clock_error=%d\nclock_phase=%u\nclock_preflight_complete=%u\n"
			"clock_bank=%u\nclock_bank_verified=%u\nclock_writes_started=%u\n"
			"clock_last_reg=0x%02x\nclock_last_status=0x%08x\n"
			"clock_recovery_used=%u\nclock_ready_samples=%u\nclock_ready=%u\n"
			"clock_engine_status=0x%02x\nclock_output_mode=0x%02x\n"
			"clock_selector_base=%u\nclock_data_valid=0x%x\nclock_raw=%u\n"
			"clock_khz=%u\nclock_valid=%u\nclock_measurement_error=%d\n"
			"clock_cleanup_complete=%u\nsignal_phase=%s\n",
			card->clock_error, clock->phase, clock->preflight_complete,
			clock->bank, clock->bank_verified, clock->writes_started,
			clock->last_reg, clock->last.status, clock->recovery_used,
			clock->ready_samples, clock->ready, clock->engine_status,
			clock->output_mode, clock->selector_base, clock->data_valid,
			clock->raw_value, clock->khz, clock->clock_valid,
			clock->measurement_error, clock->cleanup_complete,
			card->options.program_timing && card->timing.post_attempted ? "after-timing" :
			(clock->post_attempted ? "after-clock-read" : "before-clock-read"));
		for (i = 0; i < 4; i++)
			if (clock->data_valid & (1U << i))
				fprintf(out, "clock_data%u=%02x %02x\n",
						i, clock->data[i][0], clock->data[i][1]);
	}
	if (card->options.probe_signal || card->options.probe_write ||
	    card->options.initialize_receiver || card->options.calibrate_receiver ||
	    card->options.probe_clock || card->options.program_timing ||
	    card->options.probe_edid || card->options.configure_edid ||
	    card->options.start_input) {
		fprintf(out, "signal_error=%d\nsignal_valid_mask=0x%x\nsignal_transactions=%u\n"
			"signal_last_subaddr=0x%02x\nsignal_last_status=0x%08x\n"
			"signal_last_started=%u\nsignal_completion_armed=%u\n",
			card->signal_error, card->signal.valid, card->signal.transactions,
			card->signal.last_subaddr, card->signal.last.status,
			card->signal.last.started, card->signal.last.completion_armed);
		if (card->signal.valid & 1)
			fprintf(out, "receiver_bank=0x%02x\n",
					card->signal.bank);
		if (card->signal.valid & 2) {
			fputs("receiver_id=", out);
			gc573_print_hex(out, card->signal.id, 4);
			fputs("\n", out);
		}
		if (card->signal.valid & 4)
			fprintf(out, "receiver_reg13=0x%02x\nport0_5v=%u\nport0_clock_valid=%u\n",
				card->signal.port0, !!(card->signal.port0 & 1),
				!!(card->signal.port0 & 8));
		if (card->signal.valid & 8)
			fprintf(out, "receiver_reg16=0x%02x\nport1_5v=%u\nport1_clock_valid=%u\n",
				card->signal.port1, !!(card->signal.port1 & 1),
				!!(card->signal.port1 & 8));
		if (card->signal.valid & 16)
			fprintf(out, "receiver_reg19=0x%02x\nscdt=%u\n",
					card->signal.sync, !!(card->signal.sync & 0x80));
		for (i = 0; i < GC573_CONTROL_READS; i++) {
			const struct gc573_control_sample *sample = &card->signal.controls[i];
			unsigned int j;

			if (!(card->signal.valid & (1U << (i + 5))))
				continue;
			for (j = 0; j < sample->length; j++)
				fprintf(out, "receiver_reg%02x=0x%02x\n",
						sample->subaddr + j, sample->data[j]);
			if (sample->subaddr == 0x35)
				fprintf(out, "receiver_selected_port=%u\n",
						sample->data[0] & 1);
		}
	}
	if (card->options.probe_receiver) {
		fprintf(out, "receiver_gpio_before=0x%08x\nreceiver_gpio_after=0x%08x\n"
			"receiver_status_before=0x%08x\nreceiver_status_after=0x%08x\n"
			"receiver_gpio_steps=%u\nreceiver_setup_complete=%u\n",
			card->receiver.gpio_before, card->receiver.gpio_after,
			card->receiver.status_before, card->receiver.status_after,
			card->receiver.steps, card->receiver.setup_complete);
	}
	if (card->options.probe_block || card->options.probe_receiver) {
		fprintf(out, "block_test_divider=0x%08x\nblock_timeout_ms=2000\n"
			"block_prepared_status=0x%08x\nblock_started=%u\n"
			"block_completion_armed=%u\n",
			GC573_BLOCK_TEST_DIVIDER, card->block.prepared_status,
			card->block.started, card->block.completion_armed);
		fprintf(out, "block_address=0x48\nblock_error=%d\n"
			"block_initial_status=0x%08x\nblock_initial_divider=0x%08x\n"
			"block_irq_enable=0x%08x\nblock_status=0x%08x\n"
			"block_irq_status=0x%08x\nblock_cleanup_status=0x%08x\n"
			"block_fifo_bytes=%u\n",
			card->block_error, card->block.initial_status,
			card->block.initial_divider, card->block.irq_enable,
			card->block.status, card->block.irq_status,
			card->block.cleanup_status, card->block.bytes_read);
		for (i = 0; i < card->block.bytes_read; i++)
			fprintf(out, "block_rx[%u]=0x%02x\n",
					i, card->block.data[i]);
	}
	if (card->options.passthrough_only || card->options.scaled_capture ||
	    card->options.restore_capture_profile) {
		const struct gc573_passthrough_state *p = &card->external;
		fprintf(out, "passthrough_only=%u\nexternal_phase=%u\nexternal_error=%d\nexternal_active=%u\n"
			"external_waiting=%u\nexternal_edid_verified=%u\nexternal_changes=%u\n"
			"external_width=%u\nexternal_height=%u\nexternal_fps_milli=%u\n"
			"external_pixel_khz=%u\nexternal_link_khz=%u\nexternal_video_phase=%u\n"
			"external_max_tmds_khz=%u\nexternal_scdc=%u\nexternal_scdc_status_valid=%u\nexternal_scdc_status=0x%02x\nexternal_sink_lock=0x%02x\n",
			card->options.passthrough_only, READ_ONCE(p->phase), READ_ONCE(p->error), READ_ONCE(p->active),
			READ_ONCE(p->waiting), READ_ONCE(p->edid_verified), READ_ONCE(p->changes),
			READ_ONCE(p->width), READ_ONCE(p->height), READ_ONCE(p->millihz),
			READ_ONCE(p->measured.complete) ? READ_ONCE(p->measured.pixel_khz) : READ_ONCE(p->video.pixel_khz),
			READ_ONCE(p->measured.complete) ? READ_ONCE(p->measured.link_khz) : READ_ONCE(p->video.link_khz), READ_ONCE(p->video.phase),
			READ_ONCE(p->advertised.max_tmds_khz), READ_ONCE(p->advertised.scdc),
			READ_ONCE(p->scdc_status_valid), READ_ONCE(p->scdc_status), READ_ONCE(p->sink_lock));
		fprintf(out, "external_scdc_error=%d\nexternal_scdc_failures=%u\n"
			"external_ddc_status=0x%02x\nexternal_ddc_cleanup_error=%d\n"
			"external_scdc_retryable=%u\n",
			p->scdc_last_error, p->scdc_failures, p->sink.status,
			p->sink.cleanup_error, p->sink.scdc_retryable);
		fprintf(out, "external_rx13=0x%02x\nexternal_rx19=0x%02x\nexternal_tx_status=0x%02x\n"
			"external_last_status=0x%08x\nexternal_video_last_reg=0x%02x\n"
			"external_video_expected=0x%02x\nexternal_video_observed=0x%02x\n",
			READ_ONCE(p->link.rx[8]), READ_ONCE(p->link.rx[11]), READ_ONCE(p->link.tx[2]),
			READ_ONCE(p->last.status), READ_ONCE(p->video.last_reg),
			READ_ONCE(p->video.expected), READ_ONCE(p->video.observed));
		fprintf(out, "external_output_waiting=%u\nexternal_output_tx_status=0x%02x\n"
			"external_link_wait_polls=%u\nexternal_link_restarts=%u\n",
			p->video.waiting_link, p->video.tx_status,
			p->video.link_wait_polls, p->video.link_restarts);
		fprintf(out, "external_link_address=0x%x\nexternal_link_reg=0x%x\n"
			"external_link_prepared=0x%x\nexternal_link_start=0x%x\n"
			"external_link_status=0x%x\nexternal_link_armed=%u\n",
			p->link.last_address, p->link.last_reg, p->link.last.prepared_status,
			p->link.last.start_status, p->link.last.status, p->link.last.completion_armed);
		fprintf(out, "external_format_waits=%u\nexternal_format_rejected=%u\n"
			"external_format_avi=0x%x\nexternal_format_depth=0x%x\nexternal_format_cf=0x%x\n"
			"external_format_rx13=0x%x\nexternal_candidate_pixel_khz=%u\n",
			p->format_waits, p->format_rejected, p->video.avi_color, p->video.depth,
			p->video.rx_cf, p->video.rx13, p->video.pixel_khz);
	}
	if (card->options.scaled_capture) {
		const struct gc573_receiver_video_result *r = &card->hdmi.receiver_video;
		fprintf(out, "scaled_capture=1\ncombined_phase=%u\ncombined_error=%d\ncombined_ready=%u\n"
			"combined_tx_phase=%u\ncombined_receiver_phase=%u\ncombined_receiver_last=0x%x\n"
			"combined_receiver_width=%u\ncombined_receiver_height=%u\n"
			"combined_receiver_clock_min=%u\ncombined_receiver_clock_max=%u\n"
			"combined_format_waits=%u\ncombined_fpga_status=0x%x\n"
			"combined_fpga_width=%u\ncombined_fpga_height=%u\ncombined_fpga_packing=0x%x\n",
			card->combined_phase, card->combined_error, hdmi_ready(card),
			card->hdmi.video.phase, r->phase, r->last_reg, r->width, r->height,
			r->pixel_min_khz, r->pixel_max_khz, card->combined_format_waits,
			gc573_read32(card->hw, 0x1004), gc573_read32(card->hw, 0x1008),
			gc573_read32(card->hw, 0x100c), gc573_read32(card->hw, 0x1088));
	}

	if (card->options.scaled_capture)
		fprintf(out, "combined_output_waiting=%u\ncombined_output_tx_status=0x%02x\n"
			"combined_link_wait_polls=%u\ncombined_link_restarts=%u\n",
			card->hdmi.video.waiting_link, card->hdmi.video.tx_status,
			card->hdmi.video.link_wait_polls, card->hdmi.video.link_restarts);

	if (card->options.probe_sink) {
		const struct gc573_sink_result *r = &card->sink;
		fprintf(out, "sink_error=%d\nsink_phase=%u\nsink_transactions=%u\nsink_writes=%u\n"
			"sink_present=%u\nsink_bytes=%u\nsink_blocks=%u\nsink_complete=%u\n"
			"sink_status=0x%02x\nsink_last_reg=0x%02x\nsink_restored=%u\nsink_cleanup_error=%d\n",
			card->sink_error, r->phase, r->transactions, r->writes, r->sink_present,
			r->bytes, r->blocks, r->complete, r->status, r->last_reg, r->restored, r->cleanup_error);
		for (i = 0; i < r->bytes; i += 16) {
			/* "%16ph": always 16 bytes, as the kernel printed. */
			fprintf(out, "sink_edid[%03x]=", i);
			gc573_print_hex(out, r->edid + i, 16);
			fputs("\n", out);
		}
	}
	fprintf(out, "driver=gc573d\nversion=%s\nstart_read_max_us=%u\nstart_read_late=%u\n",
		GC573D_VERSION, card->start_read_max_us, card->start_read_late);
}
