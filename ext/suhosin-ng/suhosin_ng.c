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

#include "suhosin_ng.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_extensions.h"
#include "Zend/zend_system_id.h"
#include "main/SAPI.h"
#include "ext/standard/info.h"

#include <unistd.h>

#define ZEND_EXT_API __attribute__((visibility("default")))

#if PHP_VERSION_ID != 80600 && PHP_VERSION_ID != 80700
# error "This build of suhosin-ng targets PHP 8.6.0 and the PHP 8.7.0 development branch"
#endif

ZEND_BEGIN_MODULE_GLOBALS(suhosin_ng)
	suhosin_ng_request request;
ZEND_END_MODULE_GLOBALS(suhosin_ng)

static ZEND_DECLARE_MODULE_GLOBALS(suhosin_ng)

#define SUHOSIN_NG_G(v) ZEND_MODULE_GLOBALS_ACCESSOR(suhosin_ng, v)

static suhosin_ng_policy policy;
static zend_class_entry *violation_ce;
static zend_result (*previous_post_startup)(void);
static startup_func_t opcache_startup;
static int event_fd = -1;
static bool require_jit;

static PHP_INI_MH(suhosin_ng_startup_only)
{
	return stage == PHP_INI_STAGE_STARTUP ? SUCCESS : FAILURE;
}

PHP_INI_BEGIN()
	PHP_INI_ENTRY("suhosin-ng.policy_file", "", PHP_INI_SYSTEM, suhosin_ng_startup_only)
	PHP_INI_ENTRY("suhosin-ng.mode", "enforce", PHP_INI_SYSTEM, suhosin_ng_startup_only)
	PHP_INI_ENTRY("suhosin-ng.require_jit", "0", PHP_INI_SYSTEM, suhosin_ng_startup_only)
	PHP_INI_ENTRY("suhosin-ng.log_target", "stderr", PHP_INI_SYSTEM, suhosin_ng_startup_only)
PHP_INI_END()

static PHP_GINIT_FUNCTION(suhosin_ng)
{
	memset(suhosin_ng_globals, 0, sizeof(*suhosin_ng_globals));
}

static PHP_MINIT_FUNCTION(suhosin_ng)
{
	zend_class_entry ce;
	zval undef;

	REGISTER_INI_ENTRIES();
	INIT_NS_CLASS_ENTRY(ce, "SuhosinNg", "Violation", NULL);
	violation_ce = zend_register_internal_class_ex(&ce, zend_ce_error);
	violation_ce->ce_flags |= ZEND_ACC_FINAL | ZEND_ACC_NO_DYNAMIC_PROPERTIES;
	ZVAL_UNDEF(&undef);
	zend_string *rule_id = ZSTR_INIT_LITERAL("ruleId", true);
	zend_declare_typed_property(violation_ce, rule_id,
		&undef, ZEND_ACC_PUBLIC | ZEND_ACC_READONLY, NULL, (zend_type) ZEND_TYPE_INIT_CODE(IS_STRING, 0, 0));
	zend_string_release_ex(rule_id, true);
	zend_string *reason = ZSTR_INIT_LITERAL("reason", true);
	zend_declare_typed_property(violation_ce, reason,
		&undef, ZEND_ACC_PUBLIC | ZEND_ACC_READONLY, NULL, (zend_type) ZEND_TYPE_INIT_CODE(IS_STRING, 0, 0));
	zend_string_release_ex(reason, true);
	return SUCCESS;
}

static PHP_MSHUTDOWN_FUNCTION(suhosin_ng)
{
	suhosin_ng_adapters_restore();
	suhosin_ng_http_restore();
	UNREGISTER_INI_ENTRIES();
	return SUCCESS;
}

static PHP_RINIT_FUNCTION(suhosin_ng)
{
	SUHOSIN_NG_G(request).initialized = true;
	suhosin_ng_http_request_headers();
	return SUCCESS;
}

static PHP_MINFO_FUNCTION(suhosin_ng)
{
	char lost[32];
	snprintf(lost, sizeof(lost), "%lu", suhosin_ng_events_lost());

	php_info_print_table_start();
	php_info_print_table_header(2, "suhosin-ng support", "active");
	php_info_print_table_row(2, "Version", SUHOSIN_NG_VERSION);
	php_info_print_table_row(2, "PHP version", PHP_VERSION);
	php_info_print_table_row(2, "Zend build", ZEND_EXTENSION_BUILD_ID);
	php_info_print_table_row(2, "Profile", policy.engine ? "engine" : "extension");
	php_info_print_table_row(2, "Mode", policy.observe ? "observe" : "enforce");
	php_info_print_table_row(2, "Policy fingerprint", policy.fingerprint);
	suhosin_ng_engine_info();
	suhosin_ng_http_info();
	if (!policy.engine) {
		php_info_print_table_row(2, "Active adapters", "compile_string");
	}
	php_info_print_table_row(2, "Dynamic strings", policy.deny_dynamic_strings ? "deny" : "allow");
	php_info_print_table_row(2, "Event losses in this process", lost);
	suhosin_ng_opcache_info();
	suhosin_ng_adapters_info();
	php_info_print_table_end();
	DISPLAY_INI_ENTRIES();
}

static const zend_module_dep suhosin_ng_deps[] = {
	ZEND_MOD_REQUIRED("hash")
	ZEND_MOD_REQUIRED("json")
	ZEND_MOD_REQUIRED("random")
	ZEND_MOD_END
};

static zend_module_entry suhosin_ng_module = {
	STANDARD_MODULE_HEADER_EX, NULL, suhosin_ng_deps,
	SUHOSIN_NG_NAME,
	NULL,
	PHP_MINIT(suhosin_ng),
	PHP_MSHUTDOWN(suhosin_ng),
	PHP_RINIT(suhosin_ng),
	NULL,
	PHP_MINFO(suhosin_ng),
	SUHOSIN_NG_VERSION,
	PHP_MODULE_GLOBALS(suhosin_ng),
	PHP_GINIT(suhosin_ng),
	NULL,
	NULL,
	STANDARD_MODULE_PROPERTIES_EX
};

const suhosin_ng_policy *suhosin_ng_active_policy(void)
{
	return &policy;
}

suhosin_ng_request *suhosin_ng_active_request(void)
{
	return &SUHOSIN_NG_G(request);
}

void suhosin_ng_throw_violation(const char *operation, const char *rule, const char *reason)
{
	zend_object *error = zend_throw_exception_ex(violation_ce, 0, "Operation denied: %s", operation);
	zend_update_property_string(violation_ce, error, ZEND_STRL("ruleId"), rule);
	zend_update_property_string(violation_ce, error, ZEND_STRL("reason"), reason);
}

bool suhosin_ng_violation_status_measured(const char *operation, const char *rule, const char *reason,
	bool runtime, const zend_suhosin_measurement *measurement)
{
	suhosin_ng_request *request = &SUHOSIN_NG_G(request);
	if (!request->active && !request->early_fpm && SG(server_context) && !strcmp(sapi_module.name, "fpm-fcgi")) {
		*request = (suhosin_ng_request) { .early_fpm = true };
	}
	suhosin_ng_event(event_fd, &policy, request, operation, rule, reason, measurement);
	if (!policy.observe && runtime && request->active) {
		suhosin_ng_throw_violation(operation, rule, reason);
	}
	return !policy.observe;
}

bool suhosin_ng_violation_status(const char *operation, const char *rule, const char *reason, bool runtime)
{
	return suhosin_ng_violation_status_measured(operation, rule, reason, runtime, NULL);
}

bool suhosin_ng_violation_measured(const char *operation, const char *rule, const char *reason,
	const zend_suhosin_measurement *measurement)
{
	suhosin_ng_request *request = &SUHOSIN_NG_G(request);
	suhosin_ng_event(event_fd, &policy, request, operation, rule, reason, measurement);
	if (policy.observe) {
		return false;
	}
	if (!request->active) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: operation denied during startup: %s", operation);
	}
	suhosin_ng_throw_violation(operation, rule, reason);
	return true;
}

bool suhosin_ng_violation(const char *operation, const char *rule, const char *reason)
{
	return suhosin_ng_violation_measured(operation, rule, reason, NULL);
}

static zend_op_array *suhosin_ng_compile_string(
	zend_string *source, const char *filename, zend_compile_position position)
{
	if (suhosin_ng_initial_input_denied()) {
		return NULL;
	}
	if (policy.deny_dynamic_strings && suhosin_ng_violation("compile_string",
			SUHOSIN_NG_RULE_DYNAMIC_STRINGS, SUHOSIN_NG_REASON_DYNAMIC_STRINGS)) {
		return NULL;
	}
	return compile_string(source, filename, position);
}

static void suhosin_ng_verify_compile_hook(void)
{
	if (zend_compile_string != (policy.engine ? compile_string : suhosin_ng_compile_string)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: another extension replaced the compile_string adapter");
	}
}

static zend_result suhosin_ng_post_startup(void)
{
	const char *file_cache = zend_ini_string_literal("opcache.file_cache");
	const char *preload = zend_ini_string_literal("opcache.preload");
	bool expect_opcache = zend_ini_bool_literal("opcache.enable")
		&& (strcmp(sapi_module.name, "cli") || zend_ini_bool_literal("opcache.enable_cli"));
	bool configure_preload = preload && *preload;

	if (zend_ini_bool_literal("opcache.file_cache_only") || (file_cache && *file_cache)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: OPcache file cache is not supported");
	}
	if (require_jit) {
		const char *jit = zend_ini_string_literal("opcache.jit");
		if (!expect_opcache || !jit || (strcmp(jit, "function") && strcmp(jit, "tracing"))) {
			zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: require_jit needs enabled OPcache and function or tracing JIT");
		}
	}
	if (configure_preload && (!expect_opcache || !policy.code_root_count)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: preloading needs enabled OPcache and a local code policy");
	}

	const char *error = suhosin_ng_adapters_post_startup(&policy);
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: unavailable adapter: %s", error);
	}
	suhosin_ng_verify_compile_hook();
	suhosin_ng_adapters_verify();
	suhosin_ng_http_verify();
	suhosin_ng_code_before_startup();
	if (previous_post_startup && previous_post_startup() != SUCCESS) {
		return FAILURE;
	}
	suhosin_ng_code_after_startup(expect_opcache);
	suhosin_ng_opcache_check(require_jit, expect_opcache, configure_preload);
	suhosin_ng_verify_compile_hook();
	suhosin_ng_adapters_verify();
	suhosin_ng_code_verify();
	suhosin_ng_http_verify();
	return SUCCESS;
}

static void suhosin_ng_chain_post_startup(void)
{
	previous_post_startup = zend_post_startup_cb;
	zend_post_startup_cb = suhosin_ng_post_startup;
}

static int suhosin_ng_start_opcache(zend_extension *extension)
{
	/* In the built-in build OPcache can start after this extension. Wrap its
	 * completed startup registration, not the inner callback it will call. */
	extension->startup = opcache_startup;
	int result = opcache_startup(extension);
	opcache_startup = NULL;
	suhosin_ng_chain_post_startup();
	return result;
}

static zend_result suhosin_ng_startup(zend_extension *extension)
{
	if (strcmp(sapi_module.name, "cli") && strcmp(sapi_module.name, "fpm-fcgi")) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: only CLI and FPM are supported");
	}
	zend_module_entry *module = zend_register_internal_module(&suhosin_ng_module);
	if (!module || zend_startup_module_ex(module) != SUCCESS) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: cannot start internal module");
	}
	const char *mode = zend_ini_string_literal("suhosin-ng.mode");
	if (!strcmp(mode, "observe")) {
		policy.observe = true;
	} else if (strcmp(mode, "enforce")) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: mode must be observe or enforce");
	}
	const char *jit_required = zend_ini_string_literal("suhosin-ng.require_jit");
	require_jit = !strcmp(jit_required, "1");
	if (!require_jit && strcmp(jit_required, "0")) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: require_jit must be 0 or 1");
	}
	if (strcmp(zend_ini_string_literal("suhosin-ng.log_target"), "stderr")) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: log_target must be stderr");
	}
	const char *error = suhosin_ng_policy_load(&policy, zend_ini_string_literal("suhosin-ng.policy_file"));
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: %s", error);
	}
	if (zend_add_system_entropy(SUHOSIN_NG_NAME, "policy", policy.fingerprint,
			sizeof(policy.fingerprint) - 1) != SUCCESS) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: cannot register policy fingerprint");
	}
	error = suhosin_ng_engine_attach(&policy);
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: %s", error);
	}
	event_fd = suhosin_ng_events_open();
	if (event_fd < 0) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: cannot open native stderr log");
	}
	if (zend_compile_string != compile_string) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: conflicting compile_string adapter");
	}
	error = suhosin_ng_adapters_install(&policy);
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: unavailable adapter or mismatched startup condition: %s", error);
	}
	error = suhosin_ng_http_install(&policy);
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: %s", error);
	}
	error = suhosin_ng_code_install(&policy);
	if (error) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: %s", error);
	}
	if (!policy.engine) {
		zend_compile_string = suhosin_ng_compile_string;
	}
	zend_extension *opcache = zend_get_extension("Zend OPcache");
	if (opcache && (!opcache->startup || !opcache->version || strcmp(opcache->version, PHP_VERSION))) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: incompatible OPcache startup entry");
	}
	if (opcache && !zend_ini_string_literal("opcache.enable")) {
		opcache_startup = opcache->startup;
		opcache->startup = suhosin_ng_start_opcache;
	} else {
		suhosin_ng_chain_post_startup();
	}
	return SUCCESS;
}

static void suhosin_ng_shutdown(zend_extension *extension)
{
	if (zend_compile_string == suhosin_ng_compile_string) {
		zend_compile_string = compile_string;
	}
	suhosin_ng_code_restore();
	close(event_fd);
	event_fd = -1;
	suhosin_ng_policy_free(&policy);
}

static void suhosin_ng_activate(void)
{
	suhosin_ng_verify_compile_hook();
	suhosin_ng_adapters_verify();
	suhosin_ng_code_verify();
	suhosin_ng_code_activate();
	suhosin_ng_http_verify();
	suhosin_ng_request *request = &SUHOSIN_NG_G(request);
	if (!request->early_fpm) {
		*request = (suhosin_ng_request) { 0 };
	}
	request->early_fpm = false;
	request->active = true;
}

static void suhosin_ng_deactivate(void)
{
	SUHOSIN_NG_G(request) = (suhosin_ng_request) { 0 };
}

ZEND_EXTENSION();

ZEND_EXT_API zend_extension zend_extension_entry = {
	.name = SUHOSIN_NG_NAME,
	.version = SUHOSIN_NG_VERSION,
	.author = "suhosin-ng contributors",
	.URL = "",
	.copyright = "PHP Group and Contributors",
	.startup = suhosin_ng_startup,
	.shutdown = suhosin_ng_shutdown,
	.activate = suhosin_ng_activate,
	.deactivate = suhosin_ng_deactivate,
	.resource_number = -1,
};
