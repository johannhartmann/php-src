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

#include <sys/stat.h>

static bool suhosin_ng_is_string(const zval *value, const char *literal)
{
	return value && Z_TYPE_P(value) == IS_STRING
		&& zend_string_equals_cstr(Z_STR_P(value), literal, strlen(literal));
}

static bool suhosin_ng_plain_string(const zval *value)
{
	return value && Z_TYPE_P(value) == IS_STRING
		&& !memchr(Z_STRVAL_P(value), '\0', Z_STRLEN_P(value));
}

static zend_string *suhosin_ng_persistent_string(const zend_string *str)
{
	return zend_string_init(ZSTR_VAL(str), ZSTR_LEN(str), true);
}

static suhosin_ng_action suhosin_ng_read_action(const zval *value)
{
	if (suhosin_ng_is_string(value, "allow")) {
		return SUHOSIN_NG_ALLOW;
	}
	if (suhosin_ng_is_string(value, "deny")) {
		return SUHOSIN_NG_DENY;
	}
	return SUHOSIN_NG_UNSET;
}

bool suhosin_ng_is_pipe_spec(const HashTable *descriptors)
{
	if (zend_hash_num_elements(descriptors) != 3 || !zend_array_is_list(descriptors)) {
		return false;
	}
	for (uint32_t fd = 0; fd < 3; fd++) {
		const zval *entry = zend_hash_index_find(descriptors, fd);
		if (!entry || Z_TYPE_P(entry) != IS_ARRAY || zend_hash_num_elements(Z_ARRVAL_P(entry)) != 2
				|| !zend_array_is_list(Z_ARRVAL_P(entry))
				|| !suhosin_ng_is_string(zend_hash_index_find(Z_ARRVAL_P(entry), 0), "pipe")
				|| !suhosin_ng_is_string(zend_hash_index_find(Z_ARRVAL_P(entry), 1), fd == 0 ? "r" : "w")) {
			return false;
		}
	}
	return true;
}

static bool suhosin_ng_canonical_path(const zval *value, bool directory)
{
	char resolved[MAXPATHLEN];
	struct stat sb;

	if (!suhosin_ng_plain_string(value) || Z_STRVAL_P(value)[0] != '/'
			|| Z_STRLEN_P(value) >= sizeof(resolved)
			|| !VCWD_REALPATH(Z_STRVAL_P(value), resolved) || strcmp(resolved, Z_STRVAL_P(value))
			|| VCWD_STAT(resolved, &sb) != 0) {
		return false;
	}
	return directory ? S_ISDIR(sb.st_mode) : S_ISREG(sb.st_mode) && (sb.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH));
}

static bool suhosin_ng_env_name(const zend_string *name)
{
	if (!ZSTR_LEN(name)) {
		return false;
	}
	for (size_t i = 0; i < ZSTR_LEN(name); i++) {
		unsigned char ch = ZSTR_VAL(name)[i];
		if (ch != '_' && !(ch >= 'A' && ch <= 'Z') && !(ch >= 'a' && ch <= 'z')
				&& !(i && ch >= '0' && ch <= '9')) {
			return false;
		}
	}
	return true;
}

static int suhosin_ng_env_cmp(const void *left, const void *right)
{
	const suhosin_ng_env *a = left, *b = right;
	return strcmp(ZSTR_VAL(a->name), ZSTR_VAL(b->name));
}

static const char *suhosin_ng_read_process_rule(suhosin_ng_process_rule *rule, const zval *entry)
{
	HashTable *object = suhosin_ng_json_object(entry);
	const zval *program, *args, *cwd, *env, *descriptors, *item;
	zend_string *name;

	if (!object || suhosin_ng_json_fields(object) != 5) {
		return "process.allow entries must have program, args, cwd, env and descriptors";
	}
	program = zend_hash_str_find(object, ZEND_STRL("program"));
	args = zend_hash_str_find(object, ZEND_STRL("args"));
	cwd = zend_hash_str_find(object, ZEND_STRL("cwd"));
	env = zend_hash_str_find(object, ZEND_STRL("env"));
	descriptors = zend_hash_str_find(object, ZEND_STRL("descriptors"));
	if (!suhosin_ng_canonical_path(program, false) || !suhosin_ng_canonical_path(cwd, true)) {
		return "process program and cwd must be canonical absolute executable and directory paths";
	}
	if (!args || Z_TYPE_P(args) != IS_ARRAY || !zend_array_is_list(Z_ARRVAL_P(args))) {
		return "process args must be an array of strings";
	}
	HashTable *env_object = suhosin_ng_json_object(env);
	if (!env_object) {
		return "process env must be an object with named string values";
	}
	if (!descriptors || Z_TYPE_P(descriptors) != IS_ARRAY || !suhosin_ng_is_pipe_spec(Z_ARRVAL_P(descriptors))) {
		return "process descriptors must be the three standard pipes in fd order";
	}
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(args), item) {
		if (!suhosin_ng_plain_string(item)) {
			return "process args must be strings without nul bytes";
		}
	} ZEND_HASH_FOREACH_END();
	ZEND_HASH_FOREACH_STR_KEY_VAL(env_object, name, item) {
		if (name && (!suhosin_ng_env_name(name) || !suhosin_ng_plain_string(item) || !Z_STRLEN_P(item))) {
			return "process env must have valid names and nonempty string values";
		}
	} ZEND_HASH_FOREACH_END();

	rule->cwd = suhosin_ng_persistent_string(Z_STR_P(cwd));
	rule->argc = 1 + zend_hash_num_elements(Z_ARRVAL_P(args));
	rule->argv = safe_pemalloc(rule->argc, sizeof(*rule->argv), 0, true);
	rule->argv[0] = suhosin_ng_persistent_string(Z_STR_P(program));
	uint32_t i = 1;
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(args), item) {
		rule->argv[i++] = suhosin_ng_persistent_string(Z_STR_P(item));
	} ZEND_HASH_FOREACH_END();
	rule->env_count = suhosin_ng_json_fields(env_object);
	if (rule->env_count) {
		rule->env = safe_pemalloc(rule->env_count, sizeof(*rule->env), 0, true);
		i = 0;
		ZEND_HASH_FOREACH_STR_KEY_VAL(env_object, name, item) {
			if (name) {
				rule->env[i++] = (suhosin_ng_env) {
					suhosin_ng_persistent_string(name), suhosin_ng_persistent_string(Z_STR_P(item))
				};
			}
		} ZEND_HASH_FOREACH_END();
		qsort(rule->env, rule->env_count, sizeof(*rule->env), suhosin_ng_env_cmp);
	}
	return NULL;
}

static const char *suhosin_ng_read_process(suhosin_ng_policy *policy, const zval *process)
{
	HashTable *object = suhosin_ng_json_object(process);

	if (!object || suhosin_ng_json_fields(object) != 2
			|| !suhosin_ng_is_string(zend_hash_str_find(object, ZEND_STRL("default")), "deny")) {
		return "process must contain default deny and an explicit allow list";
	}
	const zval *allow = zend_hash_str_find(object, ZEND_STRL("allow"));
	if (!allow || Z_TYPE_P(allow) != IS_ARRAY || !zend_array_is_list(Z_ARRVAL_P(allow))) {
		return "process.allow must be an array";
	}
	policy->restrict_process = true;
	uint32_t count = zend_hash_num_elements(Z_ARRVAL_P(allow));
	if (count) {
#if !defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR_NP) && !defined(HAVE_POSIX_SPAWN_FILE_ACTIONS_ADDCHDIR)
		return "process allow rules require a PHP build using posix_spawn for proc_open";
#endif
		policy->process_allow = pecalloc(count, sizeof(*policy->process_allow), true);
		const zval *entry;
		ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(allow), entry) {
			const char *error = suhosin_ng_read_process_rule(&policy->process_allow[policy->process_count], entry);
			if (error) {
				return error;
			}
			policy->process_count++;
		} ZEND_HASH_FOREACH_END();
	}
	return NULL;
}

const char *suhosin_ng_ini_name(suhosin_ng_ini_key key)
{
	static const char *const names[SUHOSIN_NG_INI_COUNT] = {
		[SUHOSIN_NG_INI_URL_INCLUDE] = "allow_url_include",
		[SUHOSIN_NG_INI_SESSION_COOKIES_ONLY] = "session.use_only_cookies",
		[SUHOSIN_NG_INI_SESSION_HANDLER] = "session.save_handler",
		[SUHOSIN_NG_INI_SESSION_SERIALIZER] = "session.serialize_handler",
		[SUHOSIN_NG_INI_SESSION_STRICT] = "session.use_strict_mode",
		[SUHOSIN_NG_INI_SESSION_SECURE] = "session.cookie_secure",
		[SUHOSIN_NG_INI_SESSION_HTTPONLY] = "session.cookie_httponly",
		[SUHOSIN_NG_INI_SESSION_SAMESITE] = "session.cookie_samesite",
		[SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS] = "session.upload_progress.enabled",
		[SUHOSIN_NG_INI_MEMORY_LIMIT] = "memory_limit",
		[SUHOSIN_NG_INI_MAX_MEMORY_LIMIT] = "max_memory_limit",
		[SUHOSIN_NG_INI_MEMORY_HARD_LIMIT_PERCENT] = "memory_hard_limit_percent",
		[SUHOSIN_NG_INI_MAX_EXECUTION_TIME] = "max_execution_time",
	};
	return names[key];
}

static int suhosin_ng_name_cmp(const void *left, const void *right)
{
	const zend_string *const *a = left, *const *b = right;
	return strcmp(ZSTR_VAL(*a), ZSTR_VAL(*b));
}

bool suhosin_ng_name_allowed(const suhosin_ng_names *names, const char *name, size_t length)
{
	if (!names->count) {
		return true;
	}
	if (!name) {
		return false;
	}
	for (uint32_t i = 0; i < names->count; i++) {
		const zend_string *value = names->values[i];
		if (length == ZSTR_LEN(value) && !zend_binary_strcasecmp(name, length, ZSTR_VAL(value), length)) {
			return true;
		}
	}
	return false;
}

static bool suhosin_ng_read_names(suhosin_ng_names *names, const zval *value)
{
	if (Z_TYPE_P(value) != IS_ARRAY || !zend_array_is_list(Z_ARRVAL_P(value))
			|| !zend_hash_num_elements(Z_ARRVAL_P(value))) {
		return false;
	}
	names->values = safe_pemalloc(zend_hash_num_elements(Z_ARRVAL_P(value)), sizeof(*names->values), 0, true);
	const zval *name;
	ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(value), name) {
		if (!suhosin_ng_plain_string(name) || !Z_STRLEN_P(name)) {
			return false;
		}
		zend_string *str = suhosin_ng_persistent_string(Z_STR_P(name));
		zend_str_tolower(ZSTR_VAL(str), ZSTR_LEN(str));
		names->values[names->count++] = str;
	} ZEND_HASH_FOREACH_END();
	qsort(names->values, names->count, sizeof(*names->values), suhosin_ng_name_cmp);
	for (uint32_t i = 1; i < names->count; i++) {
		if (zend_string_equals(names->values[i - 1], names->values[i])) {
			return false;
		}
	}
	return true;
}

static const char *suhosin_ng_read_session(suhosin_ng_policy *policy, const zval *value)
{
	const HashTable *object = suhosin_ng_json_object(value);
	if (!object) {
		return "session must be an object";
	}
	uint32_t seen = 0;
	const zval *handlers = zend_hash_str_find(object, ZEND_STRL("save_handlers"));
	const zval *serializers = zend_hash_str_find(object, ZEND_STRL("serializers"));
	const zval *same_site = zend_hash_str_find(object, ZEND_STRL("cookie_samesite"));
	if (handlers) {
		seen++;
		if (!suhosin_ng_read_names(&policy->session.handlers, handlers)) {
			return "session.save_handlers must be a nonempty array of unique names";
		}
	}
	if (serializers) {
		seen++;
		if (!suhosin_ng_read_names(&policy->session.serializers, serializers)) {
			return "session.serializers must be a nonempty array of unique names";
		}
	}
	if (same_site) {
		seen++;
		if (!suhosin_ng_is_string(same_site, "Lax") && !suhosin_ng_is_string(same_site, "Strict")
				&& !suhosin_ng_is_string(same_site, "None")) {
			return "session.cookie_samesite must be Lax, Strict or None";
		}
		policy->session.same_site = suhosin_ng_persistent_string(Z_STR_P(same_site));
	}
	static const struct {
		const char *field;
		suhosin_ng_ini_key key;
	} flags[] = {
		{ "strict_ids", SUHOSIN_NG_INI_SESSION_STRICT },
		{ "cookie_secure", SUHOSIN_NG_INI_SESSION_SECURE },
		{ "cookie_httponly", SUHOSIN_NG_INI_SESSION_HTTPONLY },
		{ "upload_progress", SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS },
	};
	for (size_t i = 0; i < sizeof(flags) / sizeof(*flags); i++) {
		const zval *flag = zend_hash_str_find(object, flags[i].field, strlen(flags[i].field));
		if (!flag) {
			continue;
		}
		seen++;
		if (Z_TYPE_P(flag) != IS_TRUE && Z_TYPE_P(flag) != IS_FALSE) {
			return "session.strict_ids, cookie_secure, cookie_httponly and upload_progress must be booleans";
		}
		policy->ini[flags[i].key] = Z_TYPE_P(flag) == IS_TRUE ? SUHOSIN_NG_ALLOW : SUHOSIN_NG_DENY;
	}
	return seen == suhosin_ng_json_fields(object) ? NULL : "unknown session policy field";
}

bool suhosin_ng_parse_resource(suhosin_ng_ini_key key, const zend_string *text, zend_long *value)
{
	if (!text) {
		if (key == SUHOSIN_NG_INI_MEMORY_HARD_LIMIT_PERCENT) {
			*value = -1;
			return true;
		}
		return false;
	}
	if (!ZSTR_LEN(text) || zend_str_has_nul_byte(text)) {
		return false;
	}
	if (key == SUHOSIN_NG_INI_MAX_EXECUTION_TIME) {
		/* Core reads seconds as a decimal integer, not as an INI quantity. */
		zend_long seconds = 0;
		for (size_t i = 0; i < ZSTR_LEN(text); i++) {
			unsigned char digit = ZSTR_VAL(text)[i] - '0';
			if (digit > 9 || seconds > (ZEND_LONG_MAX - digit) / 10) {
				return false;
			}
			seconds = seconds * 10 + digit;
		}
		*value = seconds;
		return true;
	}
	zend_string *error = NULL;
	*value = zend_ini_parse_quantity(text, &error);
	if (error) {
		zend_string_release(error);
		return false;
	}
	return *value == -1 || *value >= (key == SUHOSIN_NG_INI_MEMORY_HARD_LIMIT_PERCENT ? 100 : 1);
}

static const char *suhosin_ng_read_ini(suhosin_ng_policy *policy, const zval *ini)
{
	HashTable *object = suhosin_ng_json_object(ini);
	HashTable *fixed;
	uint32_t fields = 0;

	if (!object || suhosin_ng_json_fields(object) != 1
			|| !(fixed = suhosin_ng_json_object(zend_hash_str_find(object, ZEND_STRL("fixed"))))) {
		return "ini must contain a fixed object";
	}
	for (suhosin_ng_ini_key key = 0; key <= SUHOSIN_NG_INI_SESSION_COOKIES_ONLY; key++) {
		const char *name = suhosin_ng_ini_name(key);
		const zval *value = zend_hash_str_find(fixed, name, strlen(name));
		if (!value) {
			continue;
		}
		fields++;
		if (suhosin_ng_is_string(value, "0")) {
			policy->ini[key] = SUHOSIN_NG_DENY;
		} else if (suhosin_ng_is_string(value, "1")) {
			policy->ini[key] = SUHOSIN_NG_ALLOW;
		} else {
			return "supported fixed INI values are the strings 0 and 1";
		}
	}
	for (suhosin_ng_ini_key key = SUHOSIN_NG_RESOURCE_FIRST; key < SUHOSIN_NG_INI_COUNT; key++) {
		const char *name = suhosin_ng_ini_name(key);
		const zval *config = zend_hash_str_find(fixed, name, strlen(name));
		if (!config) {
			continue;
		}
		suhosin_ng_fixed_resource *rule = &policy->resource[key - SUHOSIN_NG_RESOURCE_FIRST];
		if (Z_TYPE_P(config) != IS_STRING || !suhosin_ng_parse_resource(key, Z_STR_P(config), &rule->value)) {
			return "invalid fixed memory or execution-time INI value";
		}
		rule->set = true;
		fields++;
	}
	const suhosin_ng_fixed_resource *memory = &policy->resource[SUHOSIN_NG_INI_MEMORY_LIMIT - SUHOSIN_NG_RESOURCE_FIRST];
	const suhosin_ng_fixed_resource *maximum = &policy->resource[SUHOSIN_NG_INI_MAX_MEMORY_LIMIT - SUHOSIN_NG_RESOURCE_FIRST];
	if (memory->set && maximum->set && maximum->value != -1
			&& (memory->value == -1 || memory->value > maximum->value)) {
		return "fixed memory_limit exceeds fixed max_memory_limit";
	}
	return fields == suhosin_ng_json_fields(fixed) ? NULL : "unsupported fixed INI entry";
}

static bool suhosin_ng_data_limit(const HashTable *object, const char *name, uint64_t *limit, uint32_t *seen)
{
	const zval *value = zend_hash_str_find(object, name, strlen(name));
	*limit = UINT64_MAX;
	if (!value) {
		return true;
	}
	(*seen)++;
	if (Z_TYPE_P(value) == IS_NULL) {
		return true;
	}
	if (Z_TYPE_P(value) != IS_LONG || Z_LVAL_P(value) < 0) {
		return false;
	}
	*limit = Z_LVAL_P(value);
	return true;
}

static const char *suhosin_ng_read_data_policy(suhosin_ng_policy *policy, const zval *native)
{
	if (!policy->engine) {
		return "unserialize.native_parser requires the engine profile";
	}
	const HashTable *object = suhosin_ng_json_object(native);
	uint32_t seen = 0;
	zend_suhosin_data_limits *limits = &policy->data;
	if (!object || !suhosin_ng_data_limit(object, "input_bytes", &limits->bytes, &seen)
			|| !suhosin_ng_data_limit(object, "depth", &limits->depth, &seen)
			|| !suhosin_ng_data_limit(object, "elements", &limits->elements, &seen)) {
		return "invalid unserialize.native_parser limits";
	}
	const zval *objects = zend_hash_str_find(object, ZEND_STRL("object_values"));
	if (objects) {
		seen++;
		suhosin_ng_action action = suhosin_ng_read_action(objects);
		if (!action) {
			return "unserialize.native_parser.object_values must be allow or deny";
		}
		limits->forbid_objects = action == SUHOSIN_NG_DENY;
	}
	if (seen != suhosin_ng_json_fields(object)) {
		return "unsupported unserialize.native_parser fields";
	}
	if (limits->forbid_objects || limits->bytes != UINT64_MAX || limits->depth != UINT64_MAX || limits->elements != UINT64_MAX) {
		limits->size = sizeof(*limits);
	}
	return NULL;
}

static const char *suhosin_ng_read_unserialize(suhosin_ng_policy *policy, const zval *unserialize)
{
	HashTable *object = suhosin_ng_json_object(unserialize);
	if (!object) {
		return "unserialize must be an object";
	}
	policy->unserialize = suhosin_ng_read_action(zend_hash_str_find(object, ZEND_STRL("public_call")));
	if (!policy->unserialize) {
		return "unserialize.public_call must be allow or deny";
	}
	const zval *native = zend_hash_str_find(object, ZEND_STRL("native_parser"));
	if (native) {
		const char *error = suhosin_ng_read_data_policy(policy, native);
		if (error) {
			return error;
		}
	}
	uint32_t fields = suhosin_ng_json_fields(object) - (native != NULL);
	if (policy->unserialize == SUHOSIN_NG_DENY) {
		return fields == 1 ? NULL : "unsupported unserialize deny fields";
	}
	const zval *bytes = zend_hash_str_find(object, ZEND_STRL("input_bytes"));
	const zval *depth = zend_hash_str_find(object, ZEND_STRL("max_depth"));
	const zval *classes = zend_hash_str_find(object, ZEND_STRL("allowed_classes"));
	if (fields != 2 + (depth != NULL) + (classes != NULL)) {
		return "unknown or missing unserialize allow fields";
	}
	if (!bytes || Z_TYPE_P(bytes) != IS_LONG || Z_LVAL_P(bytes) < 0
			|| (depth && (Z_TYPE_P(depth) != IS_LONG || Z_LVAL_P(depth) <= 0))
			|| (classes && Z_TYPE_P(classes) != IS_FALSE)) {
		return "invalid unserialize limits or class option";
	}
	policy->unserialize_bytes = Z_LVAL_P(bytes);
	policy->unserialize_depth = depth ? Z_LVAL_P(depth) : 0;
	policy->unserialize_no_classes = classes != NULL;
	return NULL;
}

static const char *suhosin_ng_read_loading(suhosin_ng_policy *policy, const zval *loading)
{
	HashTable *object = suhosin_ng_json_object(loading);
	if (!object) {
		return "runtime_loading must be an object";
	}
	const zval *dl = zend_hash_str_find(object, ZEND_STRL("dl"));
	const zval *ffi = zend_hash_str_find(object, ZEND_STRL("ffi"));
	const zval *wrappers = zend_hash_str_find(object, ZEND_STRL("user_stream_wrappers"));
	if (suhosin_ng_json_fields(object) != (dl != NULL) + (ffi != NULL) + (wrappers != NULL)) {
		return "unknown runtime_loading field";
	}
	policy->dl = suhosin_ng_read_action(dl);
	policy->ffi = suhosin_ng_read_action(ffi);
	policy->wrappers = suhosin_ng_read_action(wrappers);
	if ((dl && !policy->dl) || (ffi && !policy->ffi) || (wrappers && !policy->wrappers)) {
		return "runtime_loading settings must be allow or deny";
	}
	return NULL;
}

static const char *suhosin_ng_read_resources(suhosin_ng_policy *policy, const zval *value)
{
	static const char *const fields[ZEND_SUHOSIN_RESOURCE_COUNT] = {
		[ZEND_SUHOSIN_RESOURCE_FILESYSTEM_READ] = "filesystem_read",
		[ZEND_SUHOSIN_RESOURCE_FILESYSTEM_WRITE] = "filesystem_write",
		[ZEND_SUHOSIN_RESOURCE_NETWORK_CONNECT] = "network_connect",
		[ZEND_SUHOSIN_RESOURCE_NETWORK_LISTEN] = "network_listen",
		[ZEND_SUHOSIN_RESOURCE_PROCESS_EXEC] = "process_exec",
		[ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_READ] = "environment_read",
		[ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_WRITE] = "environment_write",
	};
	const HashTable *object = suhosin_ng_json_object(value);
	if (!policy->engine) {
		return "resources requires the engine profile";
	}
	if (!object || !suhosin_ng_json_fields(object)) {
		return "resources must be a nonempty object";
	}
	uint32_t seen = 0;
	for (uint32_t i = 0; i < ZEND_SUHOSIN_RESOURCE_COUNT; i++) {
		const zval *entry = zend_hash_str_find(object, fields[i], strlen(fields[i]));
		if (!entry) {
			continue;
		}
		seen++;
		policy->resources[i] = suhosin_ng_read_action(entry);
		if (!policy->resources[i]) {
			return "resource settings must be allow or deny";
		}
	}
	if (seen != suhosin_ng_json_fields(object)) {
		return "unknown resources policy field";
	}
	policy->runtime_policy = true;
	return NULL;
}

static const char *suhosin_ng_read_expansion(suhosin_ng_policy *policy, const zval *value)
{
	const HashTable *object = suhosin_ng_json_object(value);
	uint32_t seen = 0;
	if (!policy->engine) {
		return "expansion requires the engine profile";
	}
	if (!object || !suhosin_ng_data_limit(object, "decompression_bytes",
			&policy->expansion[ZEND_SUHOSIN_EXPANSION_DECOMPRESSION], &seen)
			|| !suhosin_ng_data_limit(object, "archive_bytes",
				&policy->expansion[ZEND_SUHOSIN_EXPANSION_ARCHIVE], &seen)
			|| !suhosin_ng_data_limit(object, "request_bytes", &policy->expansion_request, &seen)) {
		return "invalid expansion limits";
	}
	if (!seen || seen != suhosin_ng_json_fields(object)) {
		return "expansion must contain only decompression_bytes, archive_bytes or request_bytes";
	}
	policy->runtime_policy = true;
	policy->expansion_policy = true;
	return NULL;
}

const char *suhosin_ng_policy_operations(suhosin_ng_policy *policy, const HashTable *document)
{
	/* Visit domains in a fixed order independently of JSON key order. */
	const zval *process = zend_hash_str_find(document, ZEND_STRL("process"));
	const zval *loading = zend_hash_str_find(document, ZEND_STRL("runtime_loading"));
	const zval *unserialize = zend_hash_str_find(document, ZEND_STRL("unserialize"));
	const zval *ini = zend_hash_str_find(document, ZEND_STRL("ini"));
	const zval *functions = zend_hash_str_find(document, ZEND_STRL("functions"));
	const zval *http = zend_hash_str_find(document, ZEND_STRL("http_input"));
	const zval *session = zend_hash_str_find(document, ZEND_STRL("session"));
	const zval *resources = zend_hash_str_find(document, ZEND_STRL("resources"));
	const zval *expansion = zend_hash_str_find(document, ZEND_STRL("expansion"));
	const char *error;

	if (suhosin_ng_json_fields(document) != 4 + (process != NULL) + (loading != NULL)
			+ (unserialize != NULL) + (ini != NULL) + (functions != NULL) + (http != NULL) + (session != NULL)
			+ (resources != NULL) + (expansion != NULL)) {
		return "unknown or missing top-level policy fields";
	}
	if ((process && (error = suhosin_ng_read_process(policy, process)))
			|| (loading && (error = suhosin_ng_read_loading(policy, loading)))
			|| (unserialize && (error = suhosin_ng_read_unserialize(policy, unserialize)))
			|| (resources && (error = suhosin_ng_read_resources(policy, resources)))
			|| (expansion && (error = suhosin_ng_read_expansion(policy, expansion)))
			|| (session && (error = suhosin_ng_read_session(policy, session)))
			|| (ini && (error = suhosin_ng_read_ini(policy, ini)))) {
		return error;
	}
	error = suhosin_ng_policy_functions(policy, document);
	return error ? error : suhosin_ng_policy_http(policy, http);
}

static void suhosin_ng_free_names(suhosin_ng_names *names)
{
	for (uint32_t i = 0; i < names->count; i++) {
		zend_string_release_ex(names->values[i], true);
	}
	if (names->values) {
		pefree(names->values, true);
	}
}

void suhosin_ng_policy_free(suhosin_ng_policy *policy)
{
	suhosin_ng_free_functions(policy);
	suhosin_ng_free_names(&policy->session.handlers);
	suhosin_ng_free_names(&policy->session.serializers);
	if (policy->session.same_site) {
		zend_string_release_ex(policy->session.same_site, true);
	}
	for (uint32_t i = 0; i < policy->code_root_count; i++) {
		zend_string_release_ex(policy->code_roots[i], true);
	}
	if (policy->code_roots) {
		pefree(policy->code_roots, true);
	}
	for (uint32_t i = 0; i < policy->process_count; i++) {
		suhosin_ng_process_rule *rule = &policy->process_allow[i];
		zend_string_release_ex(rule->cwd, true);
		for (uint32_t j = 0; j < rule->argc; j++) {
			zend_string_release_ex(rule->argv[j], true);
		}
		pefree(rule->argv, true);
		for (uint32_t j = 0; j < rule->env_count; j++) {
			zend_string_release_ex(rule->env[j].name, true);
			zend_string_release_ex(rule->env[j].value, true);
		}
		if (rule->env) {
			pefree(rule->env, true);
		}
	}
	if (policy->process_allow) {
		pefree(policy->process_allow, true);
	}
	memset(policy, 0, sizeof(*policy));
}

static void suhosin_ng_hash_number(PHP_SHA256_CTX *hash, zend_long value)
{
	char number[32];
	int length = snprintf(number, sizeof(number), ZEND_LONG_FMT "|", value);
	PHP_SHA256Update(hash, (const unsigned char *) number, length);
}

static void suhosin_ng_hash_string(PHP_SHA256_CTX *hash, const zend_string *value)
{
	suhosin_ng_hash_number(hash, ZSTR_LEN(value));
	PHP_SHA256Update(hash, (const unsigned char *) ZSTR_VAL(value), ZSTR_LEN(value));
}

static void suhosin_ng_hash_names(PHP_SHA256_CTX *hash, const suhosin_ng_names *names)
{
	suhosin_ng_hash_number(hash, names->count);
	for (uint32_t i = 0; i < names->count; i++) {
		suhosin_ng_hash_string(hash, names->values[i]);
	}
}

void suhosin_ng_hash_operations(const suhosin_ng_policy *policy, PHP_SHA256_CTX *hash)
{
	suhosin_ng_hash_number(hash, policy->dl);
	suhosin_ng_hash_number(hash, policy->ffi);
	suhosin_ng_hash_number(hash, policy->wrappers);
	suhosin_ng_hash_number(hash, policy->unserialize);
	suhosin_ng_hash_number(hash, policy->unserialize_bytes);
	suhosin_ng_hash_number(hash, policy->unserialize_depth);
	suhosin_ng_hash_number(hash, policy->unserialize_no_classes);
	suhosin_ng_hash_number(hash, policy->data.size != 0);
	if (policy->data.size) {
		/* Configured numeric values fit zend_long; -1 is the normalized null limit. */
		suhosin_ng_hash_number(hash, policy->data.bytes == UINT64_MAX ? -1 : (zend_long) policy->data.bytes);
		suhosin_ng_hash_number(hash, policy->data.depth == UINT64_MAX ? -1 : (zend_long) policy->data.depth);
		suhosin_ng_hash_number(hash, policy->data.elements == UINT64_MAX ? -1 : (zend_long) policy->data.elements);
		suhosin_ng_hash_number(hash, policy->data.forbid_objects);
	}
	for (uint32_t i = 0; i < ZEND_SUHOSIN_RESOURCE_COUNT; i++) {
		suhosin_ng_hash_number(hash, policy->resources[i]);
	}
	for (uint32_t i = 0; i < ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT; i++) {
		suhosin_ng_hash_number(hash, policy->expansion[i] == UINT64_MAX ? -1 : (zend_long) policy->expansion[i]);
	}
	suhosin_ng_hash_number(hash, policy->expansion_request == UINT64_MAX ? -1 : (zend_long) policy->expansion_request);
	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_RESOURCE_FIRST; key++) {
		suhosin_ng_hash_number(hash, policy->ini[key]);
	}
	for (suhosin_ng_ini_key key = SUHOSIN_NG_RESOURCE_FIRST; key < SUHOSIN_NG_INI_COUNT; key++) {
		const suhosin_ng_fixed_resource *rule = &policy->resource[key - SUHOSIN_NG_RESOURCE_FIRST];
		if (rule->set) {
			suhosin_ng_hash_number(hash, key);
			suhosin_ng_hash_number(hash, rule->value);
		}
	}
	suhosin_ng_hash_names(hash, &policy->session.handlers);
	suhosin_ng_hash_names(hash, &policy->session.serializers);
	suhosin_ng_hash_number(hash, policy->session.same_site != NULL);
	if (policy->session.same_site) {
		suhosin_ng_hash_string(hash, policy->session.same_site);
	}
	suhosin_ng_hash_number(hash, policy->restrict_process);
	suhosin_ng_hash_number(hash, policy->process_count);
	for (uint32_t i = 0; i < policy->process_count; i++) {
		const suhosin_ng_process_rule *rule = &policy->process_allow[i];
		suhosin_ng_hash_string(hash, rule->cwd);
		suhosin_ng_hash_number(hash, rule->argc);
		for (uint32_t j = 0; j < rule->argc; j++) {
			suhosin_ng_hash_string(hash, rule->argv[j]);
		}
		suhosin_ng_hash_number(hash, rule->env_count);
		for (uint32_t j = 0; j < rule->env_count; j++) {
			suhosin_ng_hash_string(hash, rule->env[j].name);
			suhosin_ng_hash_string(hash, rule->env[j].value);
		}
	}
}
