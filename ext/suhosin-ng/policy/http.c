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

#include "operations.h"

static bool suhosin_ng_http_limit(const HashTable *object, const char *key, uint64_t *value, uint32_t *seen)
{
	const zval *entry = zend_hash_str_find(object, key, strlen(key));
	*value = UINT64_MAX;
	if (!entry) {
		return true;
	}
	(*seen)++;
	if (Z_TYPE_P(entry) == IS_NULL) {
		return true;
	}
	if (Z_TYPE_P(entry) != IS_LONG || Z_LVAL_P(entry) < 0) {
		return false;
	}
	*value = Z_LVAL_P(entry);
	return true;
}

static bool suhosin_ng_http_action(const HashTable *object, const char *key, bool *deny, uint32_t *seen)
{
	const zval *entry = zend_hash_str_find(object, key, strlen(key));
	if (!entry) {
		return true;
	}
	(*seen)++;
	if (Z_TYPE_P(entry) != IS_STRING) {
		return false;
	}
	*deny = zend_string_equals_literal(Z_STR_P(entry), "deny");
	return *deny || zend_string_equals_literal(Z_STR_P(entry), "allow");
}

static bool suhosin_ng_http_multipart(const zval *entry, zend_suhosin_http_multipart *limits)
{
	const HashTable *object = suhosin_ng_json_object(entry);
	uint32_t seen = 0;
	if (!object || !suhosin_ng_http_limit(object, "parts", &limits->parts, &seen)
			|| !suhosin_ng_http_limit(object, "files", &limits->files, &seen)
			|| !suhosin_ng_http_limit(object, "file_bytes", &limits->file_bytes, &seen)
			|| !suhosin_ng_http_limit(object, "files_total_bytes", &limits->files_total_bytes, &seen)
			|| !suhosin_ng_http_limit(object, "header_bytes_per_part", &limits->header_bytes_per_part, &seen)
			|| !suhosin_ng_http_limit(object, "field_name_bytes", &limits->field_name_bytes, &seen)
			|| !suhosin_ng_http_limit(object, "filename_bytes", &limits->filename_bytes, &seen)) {
		return false;
	}
	const zval *incomplete = zend_hash_str_find(object, ZEND_STRL("incomplete"));
	if (incomplete) {
		seen++;
		if (Z_TYPE_P(incomplete) != IS_STRING) {
			return false;
		}
		limits->reject_incomplete = zend_string_equals_literal(Z_STR_P(incomplete), "reject");
		if (!limits->reject_incomplete && !zend_string_equals_literal(Z_STR_P(incomplete), "allow")) {
			return false;
		}
	}
	limits->enabled = limits->reject_incomplete || limits->parts != UINT64_MAX
		|| limits->files != UINT64_MAX || limits->file_bytes != UINT64_MAX
		|| limits->files_total_bytes != UINT64_MAX || limits->header_bytes_per_part != UINT64_MAX
		|| limits->field_name_bytes != UINT64_MAX || limits->filename_bytes != UINT64_MAX;
	return seen == suhosin_ng_json_fields(object);
}

const char *suhosin_ng_policy_http(suhosin_ng_policy *policy, const zval *entry)
{
	if (!entry) {
		return NULL;
	}
	const HashTable *object = suhosin_ng_json_object(entry);
	if (!object) {
		return "http_input must be an object";
	}

	static const char *const raw_keys[] = { "query_raw_bytes", "cookie_raw_bytes", "body_raw_bytes" };
	static const char *const field_keys[] = { "get", "cookie", "post" };
	ZEND_STATIC_ASSERT(ZEND_SUHOSIN_HTTP_SOURCE_COUNT == 3, "update HTTP policy keys");
	zend_suhosin_http_limits *http = &policy->http;
	uint32_t seen = 0;
	for (uint32_t i = 0; i < ZEND_SUHOSIN_HTTP_SOURCE_COUNT; i++) {
		zend_suhosin_http_fields *field = &http->fields[i];
		*field = (zend_suhosin_http_fields) { UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX };
		if (!suhosin_ng_http_limit(object, raw_keys[i], &http->raw_bytes[i], &seen)) {
			return "http_input raw limits must be nonnegative integers or null";
		}

		const zval *fields = zend_hash_str_find(object, field_keys[i], strlen(field_keys[i]));
		if (!fields) {
			continue;
		}
		seen++;
		const HashTable *config = suhosin_ng_json_object(fields);
		uint32_t field_count = 0;
		if (!config || !suhosin_ng_http_limit(config, "fields", &field->fields, &field_count)
				|| !suhosin_ng_http_limit(config, "name_bytes", &field->name_bytes, &field_count)
				|| !suhosin_ng_http_limit(config, "value_bytes", &field->value_bytes, &field_count)
				|| !suhosin_ng_http_limit(config, "decoded_bytes", &field->decoded_bytes, &field_count)
				|| !suhosin_ng_http_limit(config, "depth", &field->depth, &field_count)
				|| field_count != suhosin_ng_json_fields(config)) {
			return "invalid or unsupported http_input field limits";
		}
		if (field->fields != UINT64_MAX || field->name_bytes != UINT64_MAX || field->value_bytes != UINT64_MAX
				|| field->decoded_bytes != UINT64_MAX || field->depth != UINT64_MAX) {
			http->field_sources |= 1u << i;
		}
	}
	if (!suhosin_ng_http_action(object, "duplicate_scalar_paths", &http->forbid_duplicate, &seen)
			|| !suhosin_ng_http_action(object, "scalar_array_collisions", &http->forbid_collision, &seen)) {
		return "http_input duplicate and collision actions must be allow or deny";
	}
	const zval *multipart = zend_hash_str_find(object, ZEND_STRL("multipart"));
	if (multipart) {
		seen++;
		if (!suhosin_ng_http_multipart(multipart, &http->multipart)) {
			return "invalid or unsupported http_input multipart limits";
		}
	}
	if (seen != suhosin_ng_json_fields(object)) {
		return "unknown or unsupported http_input fields";
	}
	if (!policy->engine) {
		if (http->forbid_duplicate || http->forbid_collision
				|| http->raw_bytes[0] != UINT64_MAX || http->raw_bytes[1] != UINT64_MAX
				|| http->raw_bytes[2] != UINT64_MAX || http->fields[0].depth != UINT64_MAX
				|| http->fields[1].depth != UINT64_MAX || http->fields[2].depth != UINT64_MAX
				|| (multipart && (http->multipart.reject_incomplete || http->multipart.parts != UINT64_MAX
					|| http->multipart.header_bytes_per_part != UINT64_MAX))) {
			return "http_input raw, structural and multipart parser budgets require the engine profile";
		}
	}
	if (http->forbid_duplicate || http->forbid_collision) {
		http->field_sources = (1u << ZEND_SUHOSIN_HTTP_SOURCE_COUNT) - 1;
	}
	if (http->multipart.enabled || http->field_sources || http->raw_bytes[0] != UINT64_MAX
			|| http->raw_bytes[1] != UINT64_MAX || http->raw_bytes[2] != UINT64_MAX) {
		http->size = sizeof(*http);
	}
	return NULL;
}

static void suhosin_ng_http_hash_int(PHP_SHA256_CTX *hash, uint64_t limit)
{
	unsigned char bytes[8];
	for (size_t i = 0; i < sizeof(bytes); i++) {
		bytes[i] = limit & 0xff;
		limit >>= 8;
	}
	PHP_SHA256Update(hash, bytes, sizeof(bytes));
}

void suhosin_ng_hash_http(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash)
{
	const zend_suhosin_http_limits *http = &policy->http;
	suhosin_ng_http_hash_int(hash, http->size ? ZEND_SUHOSIN_HTTP_API_VERSION : 0);
	if (!http->size) {
		return;
	}
	suhosin_ng_http_hash_int(hash, http->field_sources);
	suhosin_ng_http_hash_int(hash, http->forbid_duplicate);
	suhosin_ng_http_hash_int(hash, http->forbid_collision);
	const zend_suhosin_http_multipart *multipart = &http->multipart;
	suhosin_ng_http_hash_int(hash, multipart->enabled);
	if (multipart->enabled) {
		suhosin_ng_http_hash_int(hash, multipart->reject_incomplete);
		suhosin_ng_http_hash_int(hash, multipart->parts);
		suhosin_ng_http_hash_int(hash, multipart->files);
		suhosin_ng_http_hash_int(hash, multipart->file_bytes);
		suhosin_ng_http_hash_int(hash, multipart->files_total_bytes);
		suhosin_ng_http_hash_int(hash, multipart->header_bytes_per_part);
		suhosin_ng_http_hash_int(hash, multipart->field_name_bytes);
		suhosin_ng_http_hash_int(hash, multipart->filename_bytes);
	}
	for (uint32_t i = 0; i < ZEND_SUHOSIN_HTTP_SOURCE_COUNT; i++) {
		const zend_suhosin_http_fields *fields = &http->fields[i];
		suhosin_ng_http_hash_int(hash, http->raw_bytes[i]);
		suhosin_ng_http_hash_int(hash, fields->fields);
		suhosin_ng_http_hash_int(hash, fields->name_bytes);
		suhosin_ng_http_hash_int(hash, fields->value_bytes);
		suhosin_ng_http_hash_int(hash, fields->decoded_bytes);
		suhosin_ng_http_hash_int(hash, fields->depth);
	}
}
