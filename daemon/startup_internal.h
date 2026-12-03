/* SPDX-License-Identifier: GPL-2.0-only */
/* startup.c decisions and storage, exposed for tests. */
#ifndef GC573_STARTUP_INTERNAL_H
#define GC573_STARTUP_INTERNAL_H
#include <stdbool.h>
#include "gc573d.h"

/* Status text as key/value pairs: lines containing '=' split at the first
 * one; a repeated key keeps its last value (a Python dict built in order).
 */
struct gc573_kv {
	const char *key, *value;
};
struct gc573_fields {
	char *text;
	struct gc573_kv *items;
	size_t count;
};
int gc573_fields_parse(const char *text, size_t length, struct gc573_fields *out);
void gc573_fields_free(struct gc573_fields *fields);
const char *gc573_fields_get(const struct gc573_fields *fields, const char *key);
/* int(value, 0) of a present key, 0 when absent or not a Python integer. */
long long gc573_fields_number(const struct gc573_fields *fields, const char *key);
bool gc573_python_int(const char *text, long long *out);

bool gc573_startup_ready(const struct gc573_fields *data);
bool gc573_startup_input_ready(const struct gc573_fields *data);
bool gc573_startup_reload_needed(enum gc573_mode mode, const struct gc573_fields *data);
bool gc573_startup_safe_link_race(const char *mode, const struct gc573_fields *data);

/* Options of a load mode ("receiver-id", "capture-wait", ...);
 * HDMI_PHASE applies to the deferred capture modes. 0 or -EINVAL.
 */
int gc573_startup_options(const char *mode, unsigned int hdmi_phase,
			  struct gc573_options *out);

#define GC573_STARTUP_PHASES 18U
struct gc573_checkpoint {
	unsigned int next;
	bool pending;
};
enum gc573_failure {
	GC573_FAILED_NONE,
	GC573_FAILED_ERROR,	/* RuntimeError */
	GC573_FAILED_STEP,	/* StepError: a status value did not match */
	GC573_FAILED_WAIT,	/* WaitingForSignal */
};
/* These return 0 (read: 1 when present, 0 when absent), or -1 with the
 * failure recorded for gc573_startup_failure().
 */
int gc573_startup_prepare(struct gc573_startup *startup);
int gc573_startup_save_checkpoint(struct gc573_startup *startup, unsigned int next,
				  bool pending);
int gc573_startup_read_checkpoint(struct gc573_startup *startup,
				  struct gc573_checkpoint *out);
int gc573_startup_clear_checkpoint(struct gc573_startup *startup);
int gc573_startup_wait_splitter(struct gc573_startup *startup, bool power_only);
enum gc573_failure gc573_startup_failure(struct gc573_startup *startup,
					 const char **message);

/* Replaceable for tests. */
extern void (*gc573_startup_sleep_ms)(unsigned int milliseconds);
extern const char *gc573_startup_boot_id_path;
#endif
