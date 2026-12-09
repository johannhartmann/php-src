/*
  +----------------------------------------------------------------------+
  | Copyright © The PHP Group and Contributors.                          |
  +----------------------------------------------------------------------+
  | This source file is subject to the Modified BSD License that is      |
  | bundled with this package in the file LICENSE, and is available      |
  | through the World Wide Web at <https://www.php.net/license/>.        |
  |                                                                      |
  | SPDX-License-Identifier: BSD-3-Clause                                |
  +----------------------------------------------------------------------+
*/

#include "../suhosin_ng.h"
#include "ext/hash/php_hash.h"
#include "ext/hash/php_hash_sha.h"
#include "main/SAPI.h"
#include "ext/random/php_random_csprng.h"

#include <fcntl.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

static _Atomic unsigned long lost_events;
static bool event_is_socket;

int suhosin_ng_events_open(void)
{
	struct stat sb;

	atomic_store_explicit(&lost_events, 0, memory_order_relaxed);
	if (fstat(STDERR_FILENO, &sb) < 0) {
		return -1;
	}
	event_is_socket = S_ISSOCK(sb.st_mode);
	if (S_ISREG(sb.st_mode) || event_is_socket) {
		/* Preserve the shared file offset, or duplicate a socket, which cannot be reopened. */
		return fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 0);
	}
	/* Rediscover pipe/terminal stderr without changing the application's descriptor flags. */
	return open("/proc/self/fd/2", O_WRONLY | O_NONBLOCK | O_CLOEXEC | O_APPEND | O_NOCTTY);
}

unsigned long suhosin_ng_events_lost(void)
{
	return atomic_load_explicit(&lost_events, memory_order_relaxed);
}

static bool suhosin_ng_request_id(suhosin_ng_request *request)
{
	static const char hex[] = "0123456789abcdef";
	unsigned char random[16];

	if (request->id[0]) {
		return true;
	}
	if (php_random_bytes_silent(random, sizeof(random)) != SUCCESS) {
		return false;
	}
	for (size_t i = 0; i < sizeof(random); i++) {
		request->id[2 * i] = hex[random[i] >> 4];
		request->id[2 * i + 1] = hex[random[i] & 15];
	}
	return true;
}

/* A source is the calling PHP file as recorded by Zend, never the rejected
 * operand, requested URL or submitted filename. Emit no raw file path. */
static const char *suhosin_ng_event_source(char *source)
{
	static const char hex[] = "0123456789abcdef";
	const zend_string *filename = zend_get_executed_filename_ex();
	if (!filename || !ZSTR_LEN(filename) || ZSTR_VAL(filename)[0] != '/') {
		return "null";
	}
	PHP_SHA256_CTX hash;
	unsigned char sum[32];
	PHP_SHA256Init(&hash);
	PHP_SHA256Update(&hash, (const unsigned char *) ZSTR_VAL(filename), ZSTR_LEN(filename));
	PHP_SHA256Final(sum, &hash);
	memcpy(source, "\"sha256:", strlen("\"sha256:"));
	char *encoded = source + strlen("\"sha256:");
	for (size_t i = 0; i < sizeof(sum); i++) {
		*encoded++ = hex[sum[i] >> 4];
		*encoded++ = hex[sum[i] & 15];
	}
	*encoded++ = '"';
	*encoded = '\0';
	return source;
}

void suhosin_ng_event(int fd, const suhosin_ng_policy *policy, suhosin_ng_request *request,
	const char *operation, const char *rule, const char *reason, const zend_suhosin_measurement *measurement)
{
	char event[768];
	char source[sizeof("\"sha256:\"") + 64];
	char numeric[sizeof(",\"limit\":18446744073709551615,\"observed\":18446744073709551615")] = "";
	const char *phase;
	int length;

	if (request->events >= policy->max_events) {
		return;
	}
	request->events++;
	if (!suhosin_ng_request_id(request)) {
		atomic_fetch_add_explicit(&lost_events, 1, memory_order_relaxed);
		return;
	}
	if (request->early_fpm) {
		phase = "request_startup";
	} else if (!request->active) {
		phase = "startup";
	} else if (EG(flags) & EG_FLAGS_IN_SHUTDOWN) {
		phase = "shutdown";
	} else {
		phase = request->initialized ? "request" : "request_startup";
	}
	if (measurement) {
		snprintf(numeric, sizeof(numeric), ",\"limit\":%" PRIu64 ",\"observed\":%" PRIu64,
			measurement->limit, measurement->observed);
	}
	/* Interpolate stable identifiers, the hashed source, and numeric metadata only. */
	length = snprintf(event, sizeof(event), "{\"schema_version\":1,"
		"\"event\":\"policy_violation\",\"decision\":\"%s\","
		"\"rule_id\":\"%s\",\"reason\":\"%s\","
		"\"policy_fingerprint\":\"%s\",\"profile\":\"%s\",\"mode\":\"%s\","
		"\"sapi\":\"%s\",\"phase\":\"%s\",\"request_id\":\"%s\","
		"\"operation\":\"%s\",\"source\":%s%s}\n",
		policy->observe ? "would_deny" : "deny", rule, reason, policy->fingerprint,
		policy->engine ? "engine" : "extension",
		policy->observe ? "observe" : "enforce", sapi_module.name, phase, request->id, operation,
		suhosin_ng_event_source(source), numeric);
	if (length < 0 || (size_t) length >= sizeof(event)) {
		atomic_fetch_add_explicit(&lost_events, 1, memory_order_relaxed);
		return;
	}
	ssize_t sent = event_is_socket
		? send(fd, event, length, MSG_DONTWAIT | MSG_NOSIGNAL)
		: write(fd, event, length);
	if (sent != length) {
		atomic_fetch_add_explicit(&lost_events, 1, memory_order_relaxed);
	}
}
