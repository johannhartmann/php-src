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
#include "Zend/zend_extensions.h"
#include "ext/json/php_json_parser.h"
#include "../zend/call_abi.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#define SUHOSIN_NG_POLICY_BYTES (1024 * 1024)
#define SUHOSIN_NG_POLICY_DEPTH 32

static int suhosin_ng_root_cmp(const void *left, const void *right)
{
	const zend_string *const *a = left, *const *b = right;
	return strcmp(ZSTR_VAL(*a), ZSTR_VAL(*b));
}

static int suhosin_ng_object_create(php_json_parser *parser, zval *object)
{
	zval marker;

	array_init(object);
	ZVAL_TRUE(&marker);
	zend_hash_index_add_new(Z_ARRVAL_P(object), SUHOSIN_NG_JSON_OBJECT_MARKER, &marker);
	return SUCCESS;
}

static int suhosin_ng_object_update(php_json_parser *parser, zval *object, zend_string *key, zval *value)
{
	/* In the 8.6 parser the callback owns the current reduction's operands on error. */
	if (UNEXPECTED(zend_hash_add(Z_ARRVAL_P(object), key, value) == NULL)) {
		parser->scanner.errcode = PHP_JSON_ERROR_SYNTAX;
		zend_string_release(key);
		zval_ptr_dtor_nogc(value);
		zval_ptr_dtor_nogc(object);
		return FAILURE;
	}
	zend_string_release(key);
	return SUCCESS;
}

static bool suhosin_ng_string_is(const zval *value, const char *expected)
{
	return value && Z_TYPE_P(value) == IS_STRING
		&& zend_string_equals_cstr(Z_STR_P(value), expected, strlen(expected));
}

static const char *suhosin_ng_code_policy(suhosin_ng_policy *policy, const HashTable *code)
{
	const zval *dynamic = zend_hash_str_find(code, ZEND_STRL("dynamic_strings"));
	const zval *roots = zend_hash_str_find(code, ZEND_STRL("local_roots"));
	const zval *immutable = zend_hash_str_find(code, ZEND_STRL("require_immutable_roots"));
	const zval *non_file = zend_hash_str_find(code, ZEND_STRL("non_file_sources"));

	if (suhosin_ng_string_is(dynamic, "deny")) {
		policy->deny_dynamic_strings = true;
	} else if (!suhosin_ng_string_is(dynamic, "allow")) {
		return "code.dynamic_strings must be allow or deny";
	}
	if (!roots && !immutable && !non_file) {
		return suhosin_ng_json_fields(code) == 1 ? NULL : "unknown code policy field";
	}
	if (suhosin_ng_json_fields(code) != 4 || !roots || Z_TYPE_P(roots) != IS_ARRAY
			|| !zend_array_is_list(Z_ARRVAL_P(roots)) || !zend_hash_num_elements(Z_ARRVAL_P(roots))
			|| !immutable || Z_TYPE_P(immutable) != IS_TRUE || !suhosin_ng_string_is(non_file, "deny")) {
		return "code provenance requires local_roots, require_immutable_roots=true and non_file_sources=deny";
	}
	policy->code_roots = safe_pemalloc(zend_hash_num_elements(Z_ARRVAL_P(roots)), sizeof(*policy->code_roots), 0, true);
	const zval *entry;
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(roots), entry) {
		if (Z_TYPE_P(entry) != IS_STRING) {
			return "code.local_roots must contain canonical absolute directories";
		}
		const char *error = suhosin_ng_code_root_check(Z_STR_P(entry), true);
		if (error) {
			return error;
		}
		policy->code_roots[policy->code_root_count++] = zend_string_init(Z_STRVAL_P(entry), Z_STRLEN_P(entry), true);
	} ZEND_HASH_FOREACH_END();
	qsort(policy->code_roots, policy->code_root_count, sizeof(*policy->code_roots), suhosin_ng_root_cmp);
	for (uint32_t i = 1; i < policy->code_root_count; i++) {
		if (zend_string_equals(policy->code_roots[i], policy->code_roots[i - 1])) {
			return "code.local_roots must not contain duplicate roots";
		}
	}
	return NULL;
}

static const char *suhosin_ng_policy_validate(suhosin_ng_policy *policy, zval *document)
{
	const zval *version, *profile, *limit, *log_arguments;
	HashTable *root = suhosin_ng_json_object(document);

	if (!root) {
		return "the policy must be a JSON object";
	}
	version = zend_hash_str_find(root, ZEND_STRL("schema_version"));
	profile = zend_hash_str_find(root, ZEND_STRL("profile"));
	HashTable *code = suhosin_ng_json_object(zend_hash_str_find(root, ZEND_STRL("code")));
	HashTable *events = suhosin_ng_json_object(zend_hash_str_find(root, ZEND_STRL("events")));
	if (!version || Z_TYPE_P(version) != IS_LONG || Z_LVAL_P(version) != 1) {
		return "policy schema_version must be 1";
	}
	if (suhosin_ng_string_is(profile, "engine")) {
		policy->engine = true;
	} else if (!suhosin_ng_string_is(profile, "extension")) {
		return "profile must be extension or engine";
	}
	if (!code) {
		return "code must be an object";
	}
	const char *error = suhosin_ng_code_policy(policy, code);
	if (error) {
		return error;
	}

	if (!events) {
		return "events must be a JSON object";
	}
	limit = zend_hash_str_find(events, ZEND_STRL("max_per_request"));
	log_arguments = zend_hash_str_find(events, ZEND_STRL("include_argument_values"));
	if (!limit || Z_TYPE_P(limit) != IS_LONG || Z_LVAL_P(limit) < 0) {
		return "events.max_per_request must be a nonnegative integer";
	}
	if (suhosin_ng_json_fields(events) != (log_arguments ? 2 : 1)
			|| (log_arguments && Z_TYPE_P(log_arguments) != IS_FALSE)) {
		return "unknown or unsupported events policy fields";
	}
	policy->max_events = Z_LVAL_P(limit);
	return suhosin_ng_policy_operations(policy, root);
}

static void suhosin_ng_policy_fingerprint(suhosin_ng_policy *policy)
{
	static const char build[] = SUHOSIN_NG_VERSION "|" PHP_VERSION "|" ZEND_EXTENSION_BUILD_ID;
	static const char hex[] = "0123456789abcdef";
	PHP_SHA256_CTX hash;
	unsigned char digest[32];
	char normalized[128];
	int len = snprintf(normalized, sizeof(normalized),
		"1|%s|%u|dynamic_strings=%s|max_events=" ZEND_LONG_FMT "|mode=%s",
		policy->engine ? "engine" : "extension", policy->data.size ? ZEND_SUHOSIN_DATA_API_VERSION
			: policy->http.size ? ZEND_SUHOSIN_HTTP_API_VERSION : policy->engine ? ZEND_SUHOSIN_CODE_API_VERSION : 0,
		policy->deny_dynamic_strings ? "deny" : "allow",
		policy->max_events, policy->observe ? "observe" : "enforce");
	ZEND_ASSERT(len > 0 && (size_t) len < sizeof(normalized));

	PHP_SHA256Init(&hash);
	PHP_SHA256Update(&hash, (const unsigned char *) build, sizeof(build));
	PHP_SHA256Update(&hash, (const unsigned char *) normalized, len);
	/* Paths are sorted, NUL-terminated and contain no embedded NUL. */
	for (uint32_t i = 0; i < policy->code_root_count; i++) {
		zend_string *root = policy->code_roots[i];
		PHP_SHA256Update(&hash, (const unsigned char *) ZSTR_VAL(root), ZSTR_LEN(root) + 1);
	}
	PHP_SHA256Update(&hash, (const unsigned char *) "", 1);
	suhosin_ng_hash_operations(policy, &hash);
	suhosin_ng_hash_functions(policy, &hash);
	suhosin_ng_hash_http(policy, &hash);
	PHP_SHA256Final(digest, &hash);
	for (size_t i = 0; i < sizeof(digest); i++) {
		policy->fingerprint[2 * i] = hex[digest[i] >> 4];
		policy->fingerprint[2 * i + 1] = hex[digest[i] & 15];
	}
	policy->fingerprint[64] = '\0';
}

const char *suhosin_ng_policy_load(suhosin_ng_policy *policy, const char *path)
{
	struct stat sb;
	zval document;
	php_json_parser parser;
	php_json_parser_methods methods;
	size_t length = 0;
	const char *error = NULL;

	for (uint32_t i = 0; i < ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT; i++) {
		policy->expansion[i] = UINT64_MAX;
	}
	policy->expansion_request = UINT64_MAX;

	if (!path || path[0] != '/') {
		return "policy_file must be an absolute path";
	}
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0) {
		return "could not open policy_file";
	}
	if (fstat(fd, &sb) < 0 || !S_ISREG(sb.st_mode) || sb.st_size > SUHOSIN_NG_POLICY_BYTES) {
		close(fd);
		return "policy_file must be a regular file of at most 1 MiB";
	}

	char *buffer = emalloc(SUHOSIN_NG_POLICY_BYTES + 2);
	while (length < SUHOSIN_NG_POLICY_BYTES + 1) {
		ssize_t used = read(fd, buffer + length, SUHOSIN_NG_POLICY_BYTES + 1 - length);
		if (!used) {
			break;
		}
		if (used < 0) {
			if (errno == EINTR) {
				continue;
			}
			error = "could not read policy_file";
			break;
		}
		length += used;
	}
	close(fd);
	if (!error && length > SUHOSIN_NG_POLICY_BYTES) {
		error = "policy_file exceeds 1 MiB";
	}
	if (!error) {
		buffer[length] = '\0';
		ZVAL_UNDEF(&document);
		php_json_parser_init(&parser, &document, buffer, length, 0, SUHOSIN_NG_POLICY_DEPTH + 1);
		methods = parser.methods;
		methods.object_create = suhosin_ng_object_create;
		methods.object_update = suhosin_ng_object_update;
		php_json_parser_init_ex(&parser, &document, buffer, length, 0,
			SUHOSIN_NG_POLICY_DEPTH + 1, &methods);
		if (php_json_parse(&parser) != SUCCESS) {
			error = "invalid policy JSON (syntax, duplicate key or depth)";
		} else {
			error = suhosin_ng_policy_validate(policy, &document);
		}
		zval_ptr_dtor_nogc(&document);
	}
	efree(buffer);
	if (!error) {
		suhosin_ng_policy_fingerprint(policy);
	} else {
		suhosin_ng_policy_free(policy);
	}
	return error;
}
