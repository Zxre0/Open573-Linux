// SPDX-License-Identifier: GPL-2.0-only
/* One line per message on stderr, with the "<N>" level prefix journald
 * understands. A single write keeps lines from different threads whole.
 */
#include <pthread.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <syslog.h>
#include <unistd.h>
#include "gc573d.h"

static pthread_mutex_t last_mutex = PTHREAD_MUTEX_INITIALIZER;
static char last_error[256];

void gc573_log(int priority, const char *format, ...)
{
	char line[1024];
	va_list args;
	int used, length;

	used = snprintf(line, sizeof(line), "<%d>", priority & 7);
	va_start(args, format);
	length = vsnprintf(line + used, sizeof(line) - used - 1, format, args);
	va_end(args);
	if (length < 0)
		return;
	used += length < (int)sizeof(line) - used - 1 ? length : (int)sizeof(line) - used - 2;
	if ((priority & 7) <= LOG_ERR) {
		pthread_mutex_lock(&last_mutex);
		line[used] = 0;
		snprintf(last_error, sizeof(last_error), "%s", strchr(line, '>') + 1);
		pthread_mutex_unlock(&last_mutex);
	}
	line[used++] = '\n';
	if (write(STDERR_FILENO, line, used) < 0)
		return;
}

void gc573_log_last_error(char *message, size_t size)
{
	pthread_mutex_lock(&last_mutex);
	snprintf(message, size, "%s", last_error);
	pthread_mutex_unlock(&last_mutex);
}
