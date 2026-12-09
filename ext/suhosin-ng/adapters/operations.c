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
#include "ext/standard/info.h"
#include "main/SAPI.h"
#ifdef HAVE_PHP_SESSION
# include "ext/session/php_session.h"
# include <dlfcn.h>
#endif

#include <fcntl.h>
#include <unistd.h>

typedef enum {
	SUHOSIN_SHELL,
	SUHOSIN_PROCESS,
	SUHOSIN_PROC_OPEN,
	SUHOSIN_ERROR_LOG,
	SUHOSIN_DL,
	SUHOSIN_FFI,
	SUHOSIN_WRAPPERS,
	SUHOSIN_UNSERIALIZE,
	SUHOSIN_SESSION_START,
	SUHOSIN_SESSION_SET_HANDLER
} suhosin_ng_operation;

/* Required means present on both stock CLI and FPM before disable_functions. */
#define SUHOSIN_NG_ADAPTERS(X) \
	X(exec, "exec", SUHOSIN_SHELL, true) \
	X(system, "system", SUHOSIN_SHELL, true) \
	X(passthru, "passthru", SUHOSIN_SHELL, true) \
	X(shell_exec, "shell_exec", SUHOSIN_SHELL, true) \
	X(popen, "popen", SUHOSIN_SHELL, true) \
	X(mail, "mail", SUHOSIN_SHELL, true) \
	X(mb_send_mail, "mb_send_mail", SUHOSIN_SHELL, false) \
	X(error_log, "error_log", SUHOSIN_ERROR_LOG, true) \
	X(pcntl_exec, "pcntl_exec", SUHOSIN_PROCESS, false) \
	X(pcntl_fork, "pcntl_fork", SUHOSIN_PROCESS, false) \
	X(proc_open, "proc_open", SUHOSIN_PROC_OPEN, true) \
	X(dl, "dl", SUHOSIN_DL, false) \
	X(cdef, "cdef", SUHOSIN_FFI, true) \
	X(load, "load", SUHOSIN_FFI, true) \
	X(scope, "scope", SUHOSIN_FFI, true) \
	X(new, "new", SUHOSIN_FFI, true) \
	X(free, "free", SUHOSIN_FFI, true) \
	X(cast, "cast", SUHOSIN_FFI, true) \
	X(type, "type", SUHOSIN_FFI, true) \
	X(typeof, "typeof", SUHOSIN_FFI, true) \
	X(arraytype, "arraytype", SUHOSIN_FFI, true) \
	X(addr, "addr", SUHOSIN_FFI, true) \
	X(sizeof, "sizeof", SUHOSIN_FFI, true) \
	X(alignof, "alignof", SUHOSIN_FFI, true) \
	X(memcpy, "memcpy", SUHOSIN_FFI, true) \
	X(memcmp, "memcmp", SUHOSIN_FFI, true) \
	X(memset, "memset", SUHOSIN_FFI, true) \
	X(string, "string", SUHOSIN_FFI, true) \
	X(isnull, "isnull", SUHOSIN_FFI, true) \
	X(stream_wrapper_register, "stream_wrapper_register", SUHOSIN_WRAPPERS, true) \
	X(stream_register_wrapper, "stream_register_wrapper", SUHOSIN_WRAPPERS, true) \
	X(stream_wrapper_unregister, "stream_wrapper_unregister", SUHOSIN_WRAPPERS, true) \
	X(stream_wrapper_restore, "stream_wrapper_restore", SUHOSIN_WRAPPERS, true) \
	X(unserialize, "unserialize", SUHOSIN_UNSERIALIZE, true) \
	X(session_start, "session_start", SUHOSIN_SESSION_START, true) \
	X(session_set_save_handler, "session_set_save_handler", SUHOSIN_SESSION_SET_HANDLER, true)

typedef struct {
	const char *name;
	suhosin_ng_operation kind;
	bool required;
	zif_handler check;
	zif_handler original;
} suhosin_ng_adapter;

typedef struct {
	int (*original)(zend_ini_entry *, zend_string *, void *, void *, void *, int);
	bool installed;
} suhosin_ng_ini_adapter;

static suhosin_ng_ini_adapter ini_adapters[SUHOSIN_NG_INI_COUNT];

#ifdef HAVE_PHP_SESSION
static const zend_module_entry *session_module;
static const ps_module *(*session_find_handler)(const char *);
static const ps_serializer *(*session_find_serializer)(const char *);
static zend_result (*session_dummy_validate)(PS_VALIDATE_SID_ARGS);

static php_ps_globals *suhosin_ng_session_globals(void)
{
#ifdef ZTS
	return TSRMG_BULK(*session_module->globals_id_ptr, php_ps_globals *);
#else
	return session_module->globals_ptr;
#endif
}

static bool suhosin_ng_session_validator(const ps_module *handler, const php_ps_globals *session)
{
	if (!handler || !handler->s_validate_sid || handler->s_validate_sid == session_dummy_validate) {
		return false;
	}
	return strcasecmp(handler->s_name, "user") || (session && !Z_ISUNDEF(session->mod_user_names.ps_validate_sid));
}

static bool suhosin_ng_session_object_validator(const zend_class_entry *ce, const php_ps_globals *session)
{
	const zend_function *validate = zend_hash_str_find_ptr(&ce->function_table, ZEND_STRL("validateid"));
	if (!validate || !(validate->common.fn_flags & ZEND_ACC_PUBLIC)
			|| (validate->common.fn_flags & (ZEND_ACC_STATIC | ZEND_ACC_ABSTRACT))) {
		return false;
	}
	if (validate->type != ZEND_INTERNAL_FUNCTION
			|| !zend_string_equals_literal_ci(validate->common.scope->name, "SessionHandler")) {
		return true;
	}
	/* PHP's forwarding validator accepts any ID if the parent wasn't opened.
	 * Only the inherited open method guarantees that it opens the backend. */
	const zend_function *open = zend_hash_str_find_ptr(&ce->function_table, ZEND_STRL("open"));
	const ps_module *backend = session->mod;
	if (backend && !strcasecmp(backend->s_name, "user")) {
		backend = session->default_mod;
	}
	return open && open->common.scope == validate->common.scope
		&& suhosin_ng_session_validator(backend, NULL);
}
#endif

static zval *suhosin_ng_arg(zend_execute_data *call, uint32_t index)
{
	if (ZEND_CALL_NUM_ARGS(call) < index) {
		return NULL;
	}
	zval *arg = ZEND_CALL_ARG(call, index);
	ZVAL_DEREF(arg);
	return arg;
}

static bool suhosin_ng_string_matches(zval *value, const zend_string *expected)
{
	if (value) {
		ZVAL_DEREF(value);
	}
	return value && Z_TYPE_P(value) == IS_STRING && zend_string_equals(Z_STR_P(value), expected);
}

static bool suhosin_ng_matches_process(const suhosin_ng_process_rule *rule, const HashTable *argv,
	zval *cwd, const HashTable *env)
{
	if (zend_hash_num_elements(argv) != rule->argc || zend_hash_num_elements(env) != rule->env_count
			|| !suhosin_ng_string_matches(cwd, rule->cwd)) {
		return false;
	}
	for (uint32_t i = 0; i < rule->argc; i++) {
		if (!suhosin_ng_string_matches(zend_hash_index_find(argv, i), rule->argv[i])) {
			return false;
		}
	}
	for (uint32_t i = 0; i < rule->env_count; i++) {
		if (!suhosin_ng_string_matches(zend_hash_find(env, rule->env[i].name), rule->env[i].value)) {
			return false;
		}
	}
	return true;
}

static const char *suhosin_ng_check_process(const suhosin_ng_policy *policy, zend_execute_data *call)
{
	zval *argv = suhosin_ng_arg(call, 1);
	zval *descriptors = suhosin_ng_arg(call, 2);
	zval *cwd = suhosin_ng_arg(call, 4);
	zval *env = suhosin_ng_arg(call, 5);
	zval *options = suhosin_ng_arg(call, 6);

	if (argv && Z_TYPE_P(argv) == IS_STRING) {
		return "shell_command_denied";
	}
	if (!argv || Z_TYPE_P(argv) != IS_ARRAY || !zend_array_is_list(Z_ARRVAL_P(argv))
			|| !descriptors || Z_TYPE_P(descriptors) != IS_ARRAY
			|| !cwd || Z_TYPE_P(cwd) != IS_STRING || !env || Z_TYPE_P(env) != IS_ARRAY
			|| (options && Z_TYPE_P(options) != IS_NULL
				&& !(Z_TYPE_P(options) == IS_ARRAY && zend_hash_num_elements(Z_ARRVAL_P(options)) == 0))) {
		return "context_unavailable";
	}
	if (!suhosin_ng_is_pipe_spec(Z_ARRVAL_P(descriptors))) {
		return "descriptors_not_allowed";
	}
	for (uint32_t i = 0; i < policy->process_count; i++) {
		const suhosin_ng_process_rule *rule = &policy->process_allow[i];
		if (suhosin_ng_matches_process(rule, Z_ARRVAL_P(argv), cwd, Z_ARRVAL_P(env))) {
			if (faccessat(AT_FDCWD, ZSTR_VAL(rule->cwd), X_OK, AT_EACCESS) != 0
					|| faccessat(AT_FDCWD, ZSTR_VAL(rule->argv[0]), X_OK, AT_EACCESS) != 0) {
				return "context_unavailable";
			}
			return NULL;
		}
	}
	return "process_not_allowed";
}

static const char *suhosin_ng_check_unserialize(const suhosin_ng_policy *policy, zend_execute_data *call,
	zend_suhosin_measurement *measurement)
{
	if (policy->unserialize == SUHOSIN_NG_DENY) {
		return "unserialize_denied";
	}
	zval *data = suhosin_ng_arg(call, 1);
	zval *options = suhosin_ng_arg(call, 2);
	if (!data || Z_TYPE_P(data) != IS_STRING || (options && Z_TYPE_P(options) != IS_ARRAY)) {
		return "context_unavailable";
	}
	if (Z_STRLEN_P(data) > (zend_ulong) policy->unserialize_bytes) {
		*measurement = (zend_suhosin_measurement) { policy->unserialize_bytes, Z_STRLEN_P(data) };
		return "input_bytes_exceeded";
	}
	HashTable *opts = options ? Z_ARRVAL_P(options) : NULL;
	if (policy->unserialize_no_classes) {
		const zval *classes = opts ? zend_hash_str_find_deref(opts, ZEND_STRL("allowed_classes")) : NULL;
		if (!classes || Z_TYPE_P(classes) != IS_FALSE) {
			return "allowed_classes_required_false";
		}
	}
	if (policy->unserialize_depth) {
		const zval *depth = opts ? zend_hash_str_find_deref(opts, ZEND_STRL("max_depth")) : NULL;
		if (depth && Z_TYPE_P(depth) != IS_LONG) {
			return "context_unavailable";
		}
		/* Do not assume the ambient parser depth of a reentrant unserialize() call. */
		if (!depth || Z_LVAL_P(depth) <= 0 || Z_LVAL_P(depth) > policy->unserialize_depth) {
			if (depth && Z_LVAL_P(depth) > policy->unserialize_depth) {
				*measurement = (zend_suhosin_measurement) { policy->unserialize_depth, Z_LVAL_P(depth) };
			}
			return "max_depth_outside_policy";
		}
		/* Native unserialize converts class-list elements before reading max_depth.
		 * No PHP callback can run between our check and the native depth read. */
		const zval *classes = zend_hash_str_find_deref(opts, ZEND_STRL("allowed_classes"));
		if (classes && Z_TYPE_P(classes) == IS_ARRAY) {
			zval *class_name;
			ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(classes), class_name) {
				ZVAL_DEREF(class_name);
				if (Z_TYPE_P(class_name) != IS_STRING) {
					return "context_unavailable";
				}
			} ZEND_HASH_FOREACH_END();
		}
	}
	return NULL;
}

static bool suhosin_ng_ini_configured(const suhosin_ng_policy *policy, suhosin_ng_ini_key key)
{
	if (key >= SUHOSIN_NG_RESOURCE_FIRST) {
		return policy->resource[key - SUHOSIN_NG_RESOURCE_FIRST].set
			|| (key == SUHOSIN_NG_INI_MAX_MEMORY_LIMIT && policy->resource[0].set);
	}
	switch (key) {
		case SUHOSIN_NG_INI_SESSION_HANDLER:
			return policy->session.handlers.count != 0 || policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW;
		case SUHOSIN_NG_INI_SESSION_SERIALIZER: return policy->session.serializers.count != 0;
		case SUHOSIN_NG_INI_SESSION_SAMESITE: return policy->session.same_site != NULL;
		default: return policy->ini[key] != SUHOSIN_NG_UNSET;
	}
}

static bool suhosin_ng_session_configured(const suhosin_ng_policy *policy)
{
	for (suhosin_ng_ini_key key = SUHOSIN_NG_INI_SESSION_COOKIES_ONLY;
			key <= SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS; key++) {
		if (suhosin_ng_ini_configured(policy, key)) {
			return true;
		}
	}
	return false;
}

static const char *suhosin_ng_ini_rule(suhosin_ng_ini_key key)
{
	static const char *const rules[SUHOSIN_NG_INI_COUNT] = {
		[SUHOSIN_NG_INI_URL_INCLUDE] = "ini.fixed",
		[SUHOSIN_NG_INI_SESSION_COOKIES_ONLY] = "ini.fixed",
		[SUHOSIN_NG_INI_SESSION_HANDLER] = "session.save_handlers",
		[SUHOSIN_NG_INI_SESSION_SERIALIZER] = "session.serializers",
		[SUHOSIN_NG_INI_SESSION_STRICT] = "session.strict_ids",
		[SUHOSIN_NG_INI_SESSION_SECURE] = "session.cookie_secure",
		[SUHOSIN_NG_INI_SESSION_HTTPONLY] = "session.cookie_httponly",
		[SUHOSIN_NG_INI_SESSION_SAMESITE] = "session.cookie_samesite",
		[SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS] = "session.upload_progress",
		[SUHOSIN_NG_INI_MEMORY_LIMIT] = "ini.fixed",
		[SUHOSIN_NG_INI_MAX_MEMORY_LIMIT] = "ini.fixed",
		[SUHOSIN_NG_INI_MEMORY_HARD_LIMIT_PERCENT] = "ini.fixed",
		[SUHOSIN_NG_INI_MAX_EXECUTION_TIME] = "ini.fixed",
	};
	return rules[key];
}

static const char *suhosin_ng_ini_reason(suhosin_ng_ini_key key)
{
	if (key >= SUHOSIN_NG_RESOURCE_FIRST) {
		return "fixed_ini_value";
	}
	switch (key) {
		case SUHOSIN_NG_INI_URL_INCLUDE:
		case SUHOSIN_NG_INI_SESSION_COOKIES_ONLY: return "fixed_ini_value";
		case SUHOSIN_NG_INI_SESSION_HANDLER: return "save_handler_denied";
		case SUHOSIN_NG_INI_SESSION_SERIALIZER: return "serializer_denied";
		default: return "session_setting_mismatch";
	}
}

static bool suhosin_ng_ini_matches(const suhosin_ng_policy *policy, suhosin_ng_ini_key key, const zend_string *value)
{
	if (key >= SUHOSIN_NG_RESOURCE_FIRST) {
		const suhosin_ng_fixed_resource *rule = &policy->resource[key - SUHOSIN_NG_RESOURCE_FIRST];
		zend_long number;
		return !rule->set || (suhosin_ng_parse_resource(key, value, &number) && number == rule->value);
	}
	switch (key) {
		case SUHOSIN_NG_INI_SESSION_HANDLER:
			return suhosin_ng_name_allowed(&policy->session.handlers, value ? ZSTR_VAL(value) : NULL, value ? ZSTR_LEN(value) : 0);
		case SUHOSIN_NG_INI_SESSION_SERIALIZER:
			return suhosin_ng_name_allowed(&policy->session.serializers, value ? ZSTR_VAL(value) : NULL, value ? ZSTR_LEN(value) : 0);
		case SUHOSIN_NG_INI_SESSION_SAMESITE:
			return value && zend_string_equals_ci(value, policy->session.same_site);
		default:
			return zend_ini_parse_bool(value) == (policy->ini[key] == SUHOSIN_NG_ALLOW);
	}
}

#ifdef HAVE_PHP_SESSION
static suhosin_ng_ini_key suhosin_ng_session_effective_mismatch(const suhosin_ng_policy *policy,
		const php_ps_globals *session, uint32_t overrides)
{
	for (suhosin_ng_ini_key key = SUHOSIN_NG_INI_SESSION_COOKIES_ONLY;
			key <= SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS; key++) {
		if (!suhosin_ng_ini_configured(policy, key) || (overrides & (1u << key))) {
			continue;
		}
		bool matches;
		switch (key) {
			case SUHOSIN_NG_INI_SESSION_HANDLER:
				matches = session->mod && suhosin_ng_name_allowed(&policy->session.handlers,
					session->mod->s_name, strlen(session->mod->s_name));
				break;
			case SUHOSIN_NG_INI_SESSION_SERIALIZER:
				matches = session->serializer && suhosin_ng_name_allowed(&policy->session.serializers,
					session->serializer->name, strlen(session->serializer->name));
				break;
			case SUHOSIN_NG_INI_SESSION_SAMESITE:
				matches = suhosin_ng_ini_matches(policy, key, session->cookie_samesite);
				break;
			default: {
				bool values[SUHOSIN_NG_INI_COUNT] = {
					[SUHOSIN_NG_INI_SESSION_COOKIES_ONLY] = session->use_only_cookies,
					[SUHOSIN_NG_INI_SESSION_STRICT] = session->use_strict_mode,
					[SUHOSIN_NG_INI_SESSION_SECURE] = session->cookie_secure,
					[SUHOSIN_NG_INI_SESSION_HTTPONLY] = session->cookie_httponly,
					[SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS] = session->rfc1867_enabled,
				};
				matches = values[key] == (policy->ini[key] == SUHOSIN_NG_ALLOW);
				break;
			}
		}
		if (!matches) {
			return key;
		}
	}
	return SUHOSIN_NG_INI_COUNT;
}
#endif

static bool suhosin_ng_check_session_start(const suhosin_ng_policy *policy, zend_execute_data *call)
{
	const zval *options = suhosin_ng_arg(call, 1);
	if (options && Z_TYPE_P(options) != IS_ARRAY) {
		return false;
	}
#ifdef HAVE_PHP_SESSION
	const php_ps_globals *session = suhosin_ng_session_globals();
	if (session->session_status == php_session_active || (session->use_cookies && SG(headers_sent))) {
		return false;
	}
	const ps_module *handler = session->mod;
	uint32_t overrides = 0;
	if (options) {
		/* session_start() otherwise continues after a rejected INI change. Inspect
		 * the native option types before applying options or opening the handler. */
		for (suhosin_ng_ini_key key = SUHOSIN_NG_INI_SESSION_COOKIES_ONLY;
				key <= SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS; key++) {
			if (key == SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS) {
				continue; /* This is not a request-local option. */
			}
			const char *name = suhosin_ng_ini_name(key) + (sizeof("session.") - 1);
			const zval *value = zend_hash_str_find(Z_ARRVAL_P(options), name, strlen(name));
			if (!value || (Z_TYPE_P(value) != IS_STRING && Z_TYPE_P(value) != IS_LONG
					&& Z_TYPE_P(value) != IS_TRUE && Z_TYPE_P(value) != IS_FALSE)) {
				continue;
			}
			zend_string *str = zval_get_string((zval *) value);
			if (key == SUHOSIN_NG_INI_SESSION_HANDLER) {
				const ps_module *proposed = session_find_handler(ZSTR_VAL(str));
				/* PHP rejects an unknown handler and cannot select user via INI. */
				if (proposed && strcasecmp(proposed->s_name, "user")) {
					handler = proposed;
				}
			}
			bool denied = suhosin_ng_ini_configured(policy, key) && !suhosin_ng_ini_matches(policy, key, str);
			zend_string_release(str);
			overrides |= 1u << key;
			if (denied && !policy->observe) {
				return suhosin_ng_violation("session_start", suhosin_ng_ini_rule(key), suhosin_ng_ini_reason(key));
			}
		}
	}
	suhosin_ng_ini_key mismatch = suhosin_ng_session_effective_mismatch(policy, session, overrides);
	if (mismatch != SUHOSIN_NG_INI_COUNT
			&& suhosin_ng_violation("session_start", suhosin_ng_ini_rule(mismatch), suhosin_ng_ini_reason(mismatch))) {
		return true;
	}
	if (policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW
			&& !suhosin_ng_session_validator(handler, session)) {
		return suhosin_ng_violation("session_start", "session.strict_ids", "session_validator_unavailable");
	}
#endif
	return false;
}

static bool suhosin_ng_check_session_set_handler(const suhosin_ng_policy *policy, zend_execute_data *call)
{
#ifdef HAVE_PHP_SESSION
	const php_ps_globals *session = suhosin_ng_session_globals();
	if (session->session_status == php_session_active || SG(headers_sent)) {
		return false;
	}
	if (!policy->observe && !suhosin_ng_name_allowed(&policy->session.handlers, ZEND_STRL("user"))) {
		return suhosin_ng_violation("session_set_save_handler", "session.save_handlers", "save_handler_denied");
	}
	if (policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW) {
		uint32_t argc = ZEND_CALL_NUM_ARGS(call);
		if (argc <= 2) {
			const zval *object = suhosin_ng_arg(call, 1);
			if (!object || Z_TYPE_P(object) != IS_OBJECT) {
				return false;
			}
			if (suhosin_ng_session_object_validator(Z_OBJCE_P(object), session)) {
				return false;
			}
		} else {
			if (argc < 6 || argc > 9) {
				return false; /* Native argument check. */
			}
			const zval *validate = suhosin_ng_arg(call, 8);
			if (validate && Z_TYPE_P(validate) != IS_NULL && Z_TYPE_P(validate) != IS_UNDEF) {
				return false; /* PHP validates the callable before changing the handler. */
			}
		}
		return suhosin_ng_violation("session_set_save_handler", "session.strict_ids", "session_validator_unavailable");
	}
#endif
	return false;
}

static bool suhosin_ng_check_operation(suhosin_ng_operation kind, const char *operation, zend_execute_data *call)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	const char *reason;

	switch (kind) {
		case SUHOSIN_ERROR_LOG: {
			zval *type = suhosin_ng_arg(call, 2);
			if (!type || Z_TYPE_P(type) == IS_UNDEF || Z_TYPE_P(type) == IS_NULL || Z_TYPE_P(type) == IS_FALSE
					|| (Z_TYPE_P(type) == IS_LONG && Z_LVAL_P(type) != 1)) {
				return false;
			}
			if (Z_TYPE_P(type) != IS_LONG && Z_TYPE_P(type) != IS_TRUE) {
				return suhosin_ng_violation(operation, "process.shell", "context_unavailable");
			}
			ZEND_FALLTHROUGH;
		}
		case SUHOSIN_SHELL:
			return suhosin_ng_violation(operation, "process.shell", "shell_command_denied");
		case SUHOSIN_PROCESS:
			return suhosin_ng_violation(operation, "process.default", "process_not_allowed");
		case SUHOSIN_PROC_OPEN:
			reason = suhosin_ng_check_process(policy, call);
			return reason && suhosin_ng_violation(operation,
				!strcmp(reason, "shell_command_denied") ? "process.shell" : "process.default", reason);
		case SUHOSIN_DL:
			return suhosin_ng_violation(operation, "runtime_loading.dl", "extension_loading_denied");
		case SUHOSIN_FFI:
			return suhosin_ng_violation(operation, "runtime_loading.ffi", "ffi_denied");
		case SUHOSIN_WRAPPERS:
			return suhosin_ng_violation(operation, "runtime_loading.user_stream_wrappers", "wrapper_change_denied");
		case SUHOSIN_UNSERIALIZE: {
			zend_suhosin_measurement measurement = { 0 };
			reason = suhosin_ng_check_unserialize(policy, call, &measurement);
			return reason && suhosin_ng_violation_measured(operation, "unserialize.public_call", reason,
				measurement.observed ? &measurement : NULL);
		}
		case SUHOSIN_SESSION_START:
			return suhosin_ng_check_session_start(policy, call);
		case SUHOSIN_SESSION_SET_HANDLER:
			return suhosin_ng_check_session_set_handler(policy, call);
	}
	ZEND_UNREACHABLE();
}

#define SUHOSIN_ENUM(id, name, kind, required) SUHOSIN_ADAPTER_##id,
typedef enum {
	SUHOSIN_NG_ADAPTERS(SUHOSIN_ENUM)
	SUHOSIN_ADAPTER_COUNT
} suhosin_ng_adapter_id;
#undef SUHOSIN_ENUM

static suhosin_ng_adapter adapters[SUHOSIN_ADAPTER_COUNT];

#define SUHOSIN_ENTRY(id, name, kind, required) \
	static ZEND_NAMED_FUNCTION(suhosin_ng_call_##id) \
	{ \
		if (suhosin_ng_check_operation(kind, (kind) == SUHOSIN_FFI ? "FFI::" name : name, execute_data)) { \
			RETURN_THROWS(); \
		} \
		adapters[SUHOSIN_ADAPTER_##id].original(INTERNAL_FUNCTION_PARAM_PASSTHRU); \
	}
SUHOSIN_NG_ADAPTERS(SUHOSIN_ENTRY)
#undef SUHOSIN_ENTRY

#define SUHOSIN_INIT(id, name, kind, required) \
	[SUHOSIN_ADAPTER_##id] = {name, kind, required, suhosin_ng_call_##id, NULL},
static suhosin_ng_adapter adapters[SUHOSIN_ADAPTER_COUNT] = {
	SUHOSIN_NG_ADAPTERS(SUHOSIN_INIT)
};
#undef SUHOSIN_INIT
#undef SUHOSIN_NG_ADAPTERS

static zend_function *suhosin_ng_find_adapter(const suhosin_ng_adapter *adapter)
{
	HashTable *table = CG(function_table);
	if (adapter->kind == SUHOSIN_FFI) {
		zend_class_entry *ffi = zend_hash_str_find_ptr(CG(class_table), ZEND_STRL("ffi"));
		if (!ffi || ffi->type != ZEND_INTERNAL_CLASS) {
			return NULL;
		}
		table = &ffi->function_table;
	}
	return zend_hash_str_find_ptr(table, adapter->name, strlen(adapter->name));
}

static bool suhosin_ng_adapter_enabled(const suhosin_ng_policy *policy, suhosin_ng_operation kind)
{
	switch (kind) {
		case SUHOSIN_SHELL:
		case SUHOSIN_PROCESS:
		case SUHOSIN_PROC_OPEN:
		case SUHOSIN_ERROR_LOG:
			return policy->restrict_process;
		case SUHOSIN_DL:
			return policy->dl == SUHOSIN_NG_DENY;
		case SUHOSIN_FFI:
			return policy->ffi == SUHOSIN_NG_DENY;
		case SUHOSIN_WRAPPERS:
			return policy->wrappers == SUHOSIN_NG_DENY;
		case SUHOSIN_UNSERIALIZE:
			return policy->unserialize != SUHOSIN_NG_UNSET;
		case SUHOSIN_SESSION_START:
			return suhosin_ng_session_configured(policy);
		case SUHOSIN_SESSION_SET_HANDLER:
			return policy->session.handlers.count || policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW;
	}
	ZEND_UNREACHABLE();
}

static bool suhosin_ng_install_function(suhosin_ng_adapter *adapter, zend_function *function)
{
	if (!function || function->type != ZEND_INTERNAL_FUNCTION
			|| function->internal_function.frameless_function_infos) {
		return false;
	}
	adapter->original = function->internal_function.handler;
	function->internal_function.handler = adapter->check;
	return true;
}

static zend_ini_entry *suhosin_ng_find_ini(suhosin_ng_ini_key key)
{
	const char *name = suhosin_ng_ini_name(key);
	return zend_hash_str_find_ptr(EG(ini_directives), name, strlen(name));
}

static const char *suhosin_ng_session_startup(const suhosin_ng_policy *policy)
{
#ifdef HAVE_PHP_SESSION
	session_module = zend_hash_str_find_ptr(&module_registry, ZEND_STRL("session"));
	session_find_handler = dlsym(RTLD_DEFAULT, "_php_find_ps_module");
	session_find_serializer = dlsym(RTLD_DEFAULT, "_php_find_ps_serializer");
	session_dummy_validate = dlsym(RTLD_DEFAULT, "php_session_validate_sid");
	if (!session_module || session_module->globals_size != sizeof(php_ps_globals)
			|| !session_find_handler || !session_find_serializer || !session_dummy_validate) {
		return "session requires the matching PHP Session module";
	}
	const php_ps_globals *session = suhosin_ng_session_globals();
	suhosin_ng_ini_key mismatch = suhosin_ng_session_effective_mismatch(policy, session, 0);
	if (mismatch != SUHOSIN_NG_INI_COUNT) {
		return suhosin_ng_ini_name(mismatch);
	}
	if (policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW
			&& !suhosin_ng_session_validator(session->mod, session)) {
		return "session.save_handler has no ID validator";
	}
	return NULL;
#else
	return "session requires the matching PHP Session module";
#endif
}

static PHP_INI_MH(suhosin_ng_fixed_ini)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();

	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_INI_COUNT; key++) {
		const char *name = suhosin_ng_ini_name(key);
		if (!ini_adapters[key].installed || !zend_string_equals_cstr(entry->name, name, strlen(name))) {
			continue;
		}
		if (stage != ZEND_INI_STAGE_STARTUP && stage != ZEND_INI_STAGE_DEACTIVATE && stage != ZEND_INI_STAGE_SHUTDOWN) {
			bool runtime = stage == ZEND_INI_STAGE_RUNTIME;
			/* FPM 8.6 applies pool directives before installing its FastCGI
			 * request context. Later FastCGI values use the same INI stage. */
			bool fpm_pool = stage == ZEND_INI_STAGE_ACTIVATE && !SG(server_context)
				&& !strcmp(sapi_module.name, "fpm-fcgi");
			bool matches = suhosin_ng_ini_matches(policy, key, new_value);
			/* Core's max_memory_limit handler also changes the effective soft limit. */
			if (matches && key == SUHOSIN_NG_INI_MAX_MEMORY_LIMIT && policy->resource[0].set) {
				zend_long number;
				matches = suhosin_ng_parse_resource(key, new_value, &number) && number == policy->resource[0].value;
			}
			if (!matches) {
				if (fpm_pool) {
					zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: mismatched FPM pool startup condition: %s", name);
				}
				if (suhosin_ng_violation_status(name, suhosin_ng_ini_rule(key), suhosin_ng_ini_reason(key), runtime)) {
					return FAILURE;
				}
			}
#ifdef HAVE_PHP_SESSION
			if (key == SUHOSIN_NG_INI_SESSION_SERIALIZER && fpm_pool
					&& (!new_value || !session_find_serializer(ZSTR_VAL(new_value)))) {
				zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: unavailable FPM pool serializer: %s", name);
			}
			if (key == SUHOSIN_NG_INI_SESSION_HANDLER) {
				const ps_module *candidate = new_value ? session_find_handler(ZSTR_VAL(new_value)) : NULL;
				if (fpm_pool && (!candidate || !strcasecmp(candidate->s_name, "user"))) {
					zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: unavailable FPM pool save handler: %s", name);
				}
				/* PHP installs the callbacks separately from selecting user.
				 * Registration and session start check that handler instead. */
				if (candidate && policy->ini[SUHOSIN_NG_INI_SESSION_STRICT] == SUHOSIN_NG_ALLOW
						&& strcasecmp(candidate->s_name, "user") && !suhosin_ng_session_validator(candidate, NULL)) {
					if (fpm_pool) {
						zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: FPM pool session.save_handler has no ID validator");
					}
					if (suhosin_ng_violation_status(name, "session.strict_ids", "session_validator_unavailable", runtime)) {
						return FAILURE;
					}
				}
			}
#endif
		}
		return ini_adapters[key].original
			? ini_adapters[key].original(entry, new_value, mh_arg1, mh_arg2, mh_arg3, stage) : SUCCESS;
	}
	return FAILURE;
}

const char *suhosin_ng_adapters_install(const suhosin_ng_policy *policy)
{
	if (policy->ffi != SUHOSIN_NG_UNSET && !zend_get_module_version("FFI")) {
		return "runtime_loading.ffi requires the native FFI module";
	}
	if (suhosin_ng_session_configured(policy)) {
		const char *error = suhosin_ng_session_startup(policy);
		if (error) {
			return error;
		}
	}
	for (suhosin_ng_adapter_id id = 0; id < SUHOSIN_ADAPTER_COUNT; id++) {
		suhosin_ng_adapter *adapter = &adapters[id];
		if (id == SUHOSIN_ADAPTER_dl || !suhosin_ng_adapter_enabled(policy, adapter->kind)) {
			continue;
		}
		zend_function *function = suhosin_ng_find_adapter(adapter);
		if (!function && !adapter->required) {
			continue;
		}
		if (!suhosin_ng_install_function(adapter, function)) {
			return adapter->name;
		}
	}
	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_INI_COUNT; key++) {
		if (!suhosin_ng_ini_configured(policy, key)) {
			continue;
		}
		zend_ini_entry *entry = suhosin_ng_find_ini(key);
		if (!entry || !suhosin_ng_ini_matches(policy, key, entry->value)) {
			return suhosin_ng_ini_name(key);
		}
		if (key >= SUHOSIN_NG_RESOURCE_FIRST) {
			const suhosin_ng_fixed_resource *rule = &policy->resource[key - SUHOSIN_NG_RESOURCE_FIRST];
			if (rule->set && ((key == SUHOSIN_NG_INI_MEMORY_LIMIT && PG(memory_limit) != rule->value)
					|| (key == SUHOSIN_NG_INI_MAX_MEMORY_LIMIT && PG(max_memory_limit) != rule->value)
					|| (key == SUHOSIN_NG_INI_MAX_EXECUTION_TIME && EG(timeout_seconds) != rule->value))) {
				return suhosin_ng_ini_name(key);
			}
		}
		ini_adapters[key] = (suhosin_ng_ini_adapter) { entry->on_modify, true };
		entry->on_modify = suhosin_ng_fixed_ini;
	}
	return NULL;
}

const char *suhosin_ng_adapters_post_startup(const suhosin_ng_policy *policy)
{
	/* CLI registers dl in its SAPI function table after Zend extension startup. */
	suhosin_ng_adapter *adapter = &adapters[SUHOSIN_ADAPTER_dl];
	if (policy->dl == SUHOSIN_NG_DENY) {
		zend_function *function = suhosin_ng_find_adapter(adapter);
		if (function && !suhosin_ng_install_function(adapter, function)) {
			return adapter->name;
		}
	}
	return NULL;
}

void suhosin_ng_adapters_verify(void)
{
	for (suhosin_ng_adapter_id id = 0; id < SUHOSIN_ADAPTER_COUNT; id++) {
		suhosin_ng_adapter *adapter = &adapters[id];
		if (!adapter->original) {
			continue;
		}
		zend_function *function = suhosin_ng_find_adapter(adapter);
		/* disable_functions removes native definitions before the first request. */
		if (function && function->type == ZEND_INTERNAL_FUNCTION
				&& function->internal_function.handler != adapter->check) {
			zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: another extension replaced the %s adapter", adapter->name);
		}
	}
	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_INI_COUNT; key++) {
		if (ini_adapters[key].installed) {
			zend_ini_entry *entry = suhosin_ng_find_ini(key);
			if (!entry || entry->on_modify != suhosin_ng_fixed_ini) {
				zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: another extension replaced the %s INI adapter",
					suhosin_ng_ini_name(key));
			}
		}
	}
}

void suhosin_ng_adapters_restore(void)
{
	for (suhosin_ng_adapter_id id = 0; id < SUHOSIN_ADAPTER_COUNT; id++) {
		suhosin_ng_adapter *adapter = &adapters[id];
		if (adapter->original) {
			zend_function *function = suhosin_ng_find_adapter(adapter);
			if (function && function->type == ZEND_INTERNAL_FUNCTION && function->internal_function.handler == adapter->check) {
				function->internal_function.handler = adapter->original;
			}
			adapter->original = NULL;
		}
	}
	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_INI_COUNT; key++) {
		if (ini_adapters[key].installed) {
			zend_ini_entry *entry = suhosin_ng_find_ini(key);
			if (entry && entry->on_modify == suhosin_ng_fixed_ini) {
				entry->on_modify = ini_adapters[key].original;
			}
			ini_adapters[key] = (suhosin_ng_ini_adapter) { 0 };
		}
	}
}

void suhosin_ng_adapters_info(void)
{
	const char *state = suhosin_ng_active_policy()->observe ? "observe only" : "enforced";

	for (suhosin_ng_adapter_id id = 0; id < SUHOSIN_ADAPTER_COUNT; id++) {
		suhosin_ng_adapter *adapter = &adapters[id];
		if (adapter->original) {
			zend_function *function = suhosin_ng_find_adapter(adapter);
			if (function && function->type == ZEND_INTERNAL_FUNCTION && function->internal_function.handler == adapter->check) {
				char name[64];
				snprintf(name, sizeof(name), "%s%s", adapter->kind == SUHOSIN_FFI ? "FFI::" : "", adapter->name);
				php_info_print_table_row(2, name, state);
			}
		}
	}
	for (suhosin_ng_ini_key key = 0; key < SUHOSIN_NG_INI_COUNT; key++) {
		if (ini_adapters[key].installed) {
			php_info_print_table_row(2, suhosin_ng_ini_name(key), state);
		}
	}
}
