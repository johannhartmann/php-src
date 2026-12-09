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

#ifndef PHP_SUHOSIN_HTTP_H
#define PHP_SUHOSIN_HTTP_H

#include "zend_suhosin.h"

typedef struct {
	const zend_suhosin_http_limits *limits;
	zend_suhosin_http_source source;
	uint64_t fields;
	uint64_t decoded;
	HashTable path_sources;
	bool path_sources_initialized;
} php_suhosin_http_budget;

bool php_suhosin_http_reject(zend_suhosin_http_source source, zend_suhosin_http_reason reason);
bool php_suhosin_http_reject_measured(zend_suhosin_http_source source, zend_suhosin_http_reason reason,
	uint64_t limit, uint64_t observed);
bool php_suhosin_http_rejected(void);
void php_suhosin_register_input(const char *name, const char *value, size_t length,
	zval *array, php_suhosin_http_budget *budget, const char *raw, size_t raw_len);
size_t php_suhosin_url_decoded_length(const char *src, size_t len);

static zend_always_inline void php_suhosin_http_budget_release(php_suhosin_http_budget *budget)
{
	if (budget->path_sources_initialized) {
		zend_hash_destroy(&budget->path_sources);
	}
}
int php_suhosin_http_status(void);
void php_suhosin_http_finish_initial(void);
void php_suhosin_http_begin_explicit(void);
bool php_suhosin_http_finish_explicit(void);
bool php_suhosin_http_record_body(size_t bytes);
const zend_suhosin_http_limits *php_suhosin_http_current(void);

static zend_always_inline const zend_suhosin_http_limits *php_suhosin_http_field_limits(zend_suhosin_http_source source)
{
	const zend_suhosin_http_limits *limits = php_suhosin_http_current();
	return limits && (limits->field_sources & (1u << source)) ? limits : NULL;
}

static zend_always_inline bool php_suhosin_http_post_enabled(const zend_suhosin_http_limits *limits)
{
	return limits && (limits->raw_bytes[ZEND_SUHOSIN_HTTP_POST] != UINT64_MAX
		|| (limits->field_sources & (1u << ZEND_SUHOSIN_HTTP_POST)) || limits->multipart.enabled);
}

static zend_always_inline bool php_suhosin_http_charge(uint64_t *total, uint64_t delta, uint64_t limit)
{
	if (UNEXPECTED(delta > UINT64_MAX - *total)) {
		*total = UINT64_MAX;
		return false;
	}
	*total += delta;
	return *total <= limit;
}

static zend_always_inline bool php_suhosin_http_start_field(php_suhosin_http_budget *budget, uint64_t native_limit)
{
	if (!budget->limits) {
		return true;
	}
	/* A violation is reported once at the first relevant terminal check. */
	uint64_t limit = MIN(native_limit, budget->limits->fields[budget->source].fields);
	return php_suhosin_http_charge(&budget->fields, 1, limit)
		|| !php_suhosin_http_reject_measured(budget->source, ZEND_SUHOSIN_HTTP_FIELDS,
			limit, budget->fields);
}

static zend_always_inline bool php_suhosin_http_field_bytes(php_suhosin_http_budget *budget, size_t name, size_t value)
{
	const zend_suhosin_http_fields *limits = &budget->limits->fields[budget->source];
	if (name > limits->name_bytes && php_suhosin_http_reject_measured(budget->source, ZEND_SUHOSIN_HTTP_NAME_BYTES,
			limits->name_bytes, name)) {
		return false;
	}
	if (value > limits->value_bytes && php_suhosin_http_reject_measured(budget->source, ZEND_SUHOSIN_HTTP_VALUE_BYTES,
			limits->value_bytes, value)) {
		return false;
	}
	bool name_ok = php_suhosin_http_charge(&budget->decoded, name, limits->decoded_bytes);
	bool value_ok = php_suhosin_http_charge(&budget->decoded, value, limits->decoded_bytes);
	return (name_ok && value_ok) || !php_suhosin_http_reject_measured(budget->source, ZEND_SUHOSIN_HTTP_DECODED_BYTES,
			limits->decoded_bytes, budget->decoded);
}

static zend_always_inline bool php_suhosin_http_depth(const php_suhosin_http_budget *budget, uint64_t depth)
{
	return !budget || depth <= budget->limits->fields[budget->source].depth
		|| !php_suhosin_http_reject_measured(budget->source, ZEND_SUHOSIN_HTTP_DEPTH,
			budget->limits->fields[budget->source].depth, depth);
}

#endif
