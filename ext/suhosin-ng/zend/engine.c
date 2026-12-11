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
#include "call_abi.h"
#include "Zend/zend_fibers.h"
#include "ext/standard/info.h"
#include "main/SAPI.h"

#include <dlfcn.h>

static const zend_suhosin_api *core_api;
static bool p1_registered;
static bool p2_registered;
static bool p3_registered;
static bool p4_registered;
static bool p5_resources_registered;
static bool p5_expansion_registered;

zend_result suhosin_ng_check_code(const zend_suhosin_code_context *context);

static int suhosin_ng_compare_function(const suhosin_ng_function_rule *rule, const zend_function *function)
{
	const zend_string *scope = function->common.scope ? function->common.scope->name : NULL;
	const zend_string *name = function->common.function_name;
	int match = scope ? zend_binary_strcasecmp(ZSTR_VAL(scope), ZSTR_LEN(scope), ZSTR_VAL(rule->scope), ZSTR_LEN(rule->scope))
		: ZSTR_LEN(rule->scope) ? -1 : 0;
	return match ? match : zend_binary_strcasecmp(ZSTR_VAL(name), ZSTR_LEN(name), ZSTR_VAL(rule->name), ZSTR_LEN(rule->name));
}

static uint32_t suhosin_ng_select_function(const zend_function *function)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	uint32_t low = 0, high = policy->function_count;
	if (!function->common.function_name) {
		return 0;
	}
	while (low < high) {
		uint32_t mid = low + (high - low) / 2;
		int match = suhosin_ng_compare_function(&policy->functions[mid], function);
		if (match == 0) {
			return mid + 1;
		}
		if (match < 0) {
			high = mid;
		} else {
			low = mid + 1;
		}
	}
	return policy->max_call_depth ? ZEND_SUHOSIN_MAX_CALL_SELECTOR : 0;
}

static uint64_t suhosin_ng_call_depth(const zend_suhosin_call_context *context, uint64_t stop)
{
	const zend_fiber *fiber = EG(active_fiber);
	const zend_execute_data *bottom = fiber ? fiber->stack_bottom : NULL;
	/* The frame being admitted is not linked yet. Walk active callers,
	 * stopping before the synthetic Fiber frame that links to its resumer. */
	uint64_t depth = 1;
	for (const zend_execute_data *frame = context->caller; frame && frame != bottom; frame = frame->prev_execute_data) {
		if (frame != context->call && frame->func && frame->func->common.function_name) {
			if (++depth == stop) {
				break;
			}
		}
	}
	return depth;
}

static zend_result suhosin_ng_check_function(const zend_suhosin_call_context *context)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	if (!context || context->size != sizeof(*context) || !context->selector || !context->call) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P1 call context");
	}
	const char *operation = "function_call";
	const char *reason = "function_denied";
	switch (context->phase) {
		case ZEND_SUHOSIN_CALL_ENTER: break;
		case ZEND_SUHOSIN_GENERATOR_START: operation = "generator_start"; break;
		case ZEND_SUHOSIN_GENERATOR_RESUME: operation = "generator_resume"; break;
		case ZEND_SUHOSIN_GENERATOR_CLOSE: operation = "generator_close"; break;
		default: zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P1 call phase");
	}
	bool depth_only = policy->max_call_depth && context->selector == ZEND_SUHOSIN_MAX_CALL_SELECTOR;
	if (!depth_only && context->selector > policy->function_count) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P1 selector");
	}
	if (policy->max_call_depth) {
		uint64_t limit = policy->max_call_depth;
		/* Once the log is capped, only the first crossing matters. */
		uint64_t stop = suhosin_ng_active_request()->events < policy->max_events ? UINT64_MAX : limit + 1;
		zend_suhosin_measurement measurement = { limit, suhosin_ng_call_depth(context, stop) };
		if (measurement.observed > measurement.limit
				&& suhosin_ng_violation_measured(operation, "functions.max_depth", "call_depth_exceeded", &measurement)) {
			return FAILURE;
		}
	}
	if (depth_only) {
		return SUCCESS;
	}
	const suhosin_ng_function_rule *rule = &policy->functions[context->selector - 1];
	if (rule->argument) {
		const zval *value = NULL;
		if (rule->argument <= ZEND_CALL_NUM_ARGS(context->call)
				&& (context->phase == ZEND_SUHOSIN_CALL_ENTER
					|| rule->argument <= context->call->func->common.num_args)) {
			value = ZEND_CALL_ARG(context->call, rule->argument);
			ZVAL_DEREF(value);
		}
		if (!value || Z_TYPE_P(value) != IS_STRING) {
			reason = "context_unavailable";
		} else if (Z_STRLEN_P(value) < ZSTR_LEN(rule->prefix)
				|| memcmp(Z_STRVAL_P(value), ZSTR_VAL(rule->prefix), ZSTR_LEN(rule->prefix))) {
			return SUCCESS;
		} else {
			reason = "argument_prefix_denied";
		}
	}
	return suhosin_ng_violation(operation, "functions.deny", reason) ? FAILURE : SUCCESS;
}

static unsigned char suhosin_ng_nibble(unsigned char value)
{
	return value <= '9' ? value - '0' : value - 'a' + 10;
}

static const char *const suhosin_ng_http_operations[] = { "http_query", "http_cookie", "http_form" };
static const char *const suhosin_ng_http_rules[] = { "http_input.get", "http_input.cookie", "http_input.post" };
static const char *const suhosin_ng_http_reasons[] = {
	[ZEND_SUHOSIN_HTTP_RAW_BYTES] = "raw_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_FIELDS] = "field_count_exceeded",
	[ZEND_SUHOSIN_HTTP_NAME_BYTES] = "name_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_VALUE_BYTES] = "value_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_DECODED_BYTES] = "decoded_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_DEPTH] = "depth_exceeded",
	[ZEND_SUHOSIN_HTTP_DUPLICATE] = "duplicate_scalar_path",
	[ZEND_SUHOSIN_HTTP_NORMALIZED_COLLISION] = "normalized_path_collision",
	[ZEND_SUHOSIN_HTTP_COLLISION] = "scalar_array_collision",
	[ZEND_SUHOSIN_HTTP_INCOMPLETE] = "incomplete_input",
	[ZEND_SUHOSIN_HTTP_INTERNAL] = "incompatible_http_parser",
	[ZEND_SUHOSIN_HTTP_PARTS] = "multipart_parts_exceeded",
	[ZEND_SUHOSIN_HTTP_FILES] = "multipart_files_exceeded",
	[ZEND_SUHOSIN_HTTP_FILE_BYTES] = "multipart_file_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_FILES_BYTES] = "multipart_total_file_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_HEADER_BYTES] = "multipart_header_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_PART_NAME_BYTES] = "multipart_field_name_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_FILENAME_BYTES] = "multipart_filename_bytes_exceeded",
	[ZEND_SUHOSIN_HTTP_MALFORMED_MULTIPART] = "malformed_multipart",
};

static const char *suhosin_ng_http_rule(const zend_suhosin_http_context *context)
{
	return context->reason >= ZEND_SUHOSIN_HTTP_PARTS || context->reason == ZEND_SUHOSIN_HTTP_INCOMPLETE
		? "http_input.multipart" : suhosin_ng_http_rules[context->source];
}

static bool suhosin_ng_http_context_valid(const zend_suhosin_http_context *context)
{
	return (context->size == sizeof(*context) || context->size == sizeof(zend_suhosin_http_measured_context))
		&& (unsigned int) context->source < ZEND_SUHOSIN_HTTP_SOURCE_COUNT
		&& (unsigned int) context->reason < sizeof(suhosin_ng_http_reasons) / sizeof(*suhosin_ng_http_reasons);
}

static bool suhosin_ng_check_http(const zend_suhosin_http_context *context)
{
	const zend_suhosin_measurement *measurement = context->size == sizeof(zend_suhosin_http_measured_context)
		? &((const zend_suhosin_http_measured_context *) context)->measurement : NULL;
	return suhosin_ng_check_http_measured(context, measurement);
}

bool suhosin_ng_check_http_measured(const zend_suhosin_http_context *context,
	const zend_suhosin_measurement *measurement)
{
	if (!suhosin_ng_http_context_valid(context)) {
		suhosin_ng_violation_status("http_input", "http_input", "invalid_parser_context", false);
		return true;
	}
	return suhosin_ng_violation_status_measured(
		context->explicit_parse ? "request_parse_body" : suhosin_ng_http_operations[context->source],
		suhosin_ng_http_rule(context), suhosin_ng_http_reasons[context->reason], false, measurement);
}

void suhosin_ng_throw_http(const zend_suhosin_http_context *context)
{
	if (!suhosin_ng_http_context_valid(context) || context->reason == ZEND_SUHOSIN_HTTP_INTERNAL) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: incompatible HTTP parser context");
	}
	suhosin_ng_throw_violation("request_parse_body", suhosin_ng_http_rule(context),
		suhosin_ng_http_reasons[context->reason]);
}

static const char *const suhosin_ng_data_operations[] = {
	[ZEND_SUHOSIN_DATA_PUBLIC] = "unserialize",
	[ZEND_SUHOSIN_DATA_NATIVE] = "native_unserialize",
	[ZEND_SUHOSIN_DATA_SESSION_READ] = "session_decode",
	[ZEND_SUHOSIN_DATA_SESSION_WRITE] = "session_commit",
};

static const char *const suhosin_ng_data_reasons[] = {
	[ZEND_SUHOSIN_DATA_BYTES] = "data_bytes_exceeded",
	[ZEND_SUHOSIN_DATA_DEPTH] = "data_depth_exceeded",
	[ZEND_SUHOSIN_DATA_ELEMENTS] = "data_elements_exceeded",
	[ZEND_SUHOSIN_DATA_OBJECT] = "object_value_denied",
	[ZEND_SUHOSIN_DATA_SERIALIZER] = "incompatible_session_serializer",
};

static bool suhosin_ng_data_context_valid(const zend_suhosin_data_context *context)
{
	return (context->size == sizeof(*context) || context->size == sizeof(zend_suhosin_data_measured_context))
		&& (unsigned int) context->source < sizeof(suhosin_ng_data_operations) / sizeof(*suhosin_ng_data_operations)
		&& (unsigned int) context->reason < sizeof(suhosin_ng_data_reasons) / sizeof(*suhosin_ng_data_reasons);
}

static bool suhosin_ng_check_data(const zend_suhosin_data_context *context)
{
	if (!suhosin_ng_data_context_valid(context)) {
		suhosin_ng_violation_status("native_unserialize", "unserialize.native_parser", "invalid_data_context", false);
		return true;
	}
	const zend_suhosin_measurement *measurement = context->size == sizeof(zend_suhosin_data_measured_context)
		? &((const zend_suhosin_data_measured_context *) context)->measurement : NULL;
	return suhosin_ng_violation_status_measured(suhosin_ng_data_operations[context->source], "unserialize.native_parser",
		suhosin_ng_data_reasons[context->reason], false, measurement);
}

static void suhosin_ng_throw_data(const zend_suhosin_data_context *context)
{
	if (!suhosin_ng_data_context_valid(context)) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: incompatible native data context");
	}
	suhosin_ng_throw_violation(suhosin_ng_data_operations[context->source], "unserialize.native_parser",
		suhosin_ng_data_reasons[context->reason]);
}

static const char *const suhosin_ng_resource_operations[ZEND_SUHOSIN_RESOURCE_COUNT] = {
	[ZEND_SUHOSIN_RESOURCE_FILESYSTEM_READ] = "filesystem_read",
	[ZEND_SUHOSIN_RESOURCE_FILESYSTEM_WRITE] = "filesystem_write",
	[ZEND_SUHOSIN_RESOURCE_NETWORK_CONNECT] = "network_connect",
	[ZEND_SUHOSIN_RESOURCE_NETWORK_LISTEN] = "network_listen",
	[ZEND_SUHOSIN_RESOURCE_PROCESS_EXEC] = "process_exec",
	[ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_READ] = "environment_read",
	[ZEND_SUHOSIN_RESOURCE_ENVIRONMENT_WRITE] = "environment_write",
};

static zend_result suhosin_ng_check_resource(const zend_suhosin_resource_context *context)
{
	if (!context || context->size != sizeof(*context)
			|| (unsigned int) context->operation >= ZEND_SUHOSIN_RESOURCE_COUNT
			|| (!context->resource && context->resource_length)) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P5 resource context");
	}
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	if (policy->resources[context->operation] != SUHOSIN_NG_DENY) {
		return SUCCESS;
	}
	return suhosin_ng_violation_status(suhosin_ng_resource_operations[context->operation],
		"resources", "resource_denied", false) ? FAILURE : SUCCESS;
}

static zend_result suhosin_ng_charge_expansion(const zend_suhosin_expansion_context *context)
{
	static const char *const operations[ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT] = {
		[ZEND_SUHOSIN_EXPANSION_DECOMPRESSION] = "decompression",
		[ZEND_SUHOSIN_EXPANSION_ARCHIVE] = "archive_extraction",
	};
	static const char *const rules[ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT] = {
		[ZEND_SUHOSIN_EXPANSION_DECOMPRESSION] = "expansion.decompression_bytes",
		[ZEND_SUHOSIN_EXPANSION_ARCHIVE] = "expansion.archive_bytes",
	};
	if (!context || context->size != sizeof(*context)
			|| (unsigned int) context->source >= ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P5 expansion context");
	}
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	suhosin_ng_request *request = suhosin_ng_active_request();
	uint64_t request_total = UINT64_MAX - request->expansion_bytes < context->added_bytes
		? UINT64_MAX : request->expansion_bytes + context->added_bytes;
	if (context->operation_bytes > policy->expansion[context->source]) {
		zend_suhosin_measurement measurement = {
			policy->expansion[context->source], context->operation_bytes,
		};
		if (suhosin_ng_violation_status_measured(operations[context->source], rules[context->source],
				"output_bytes_exceeded", false, &measurement)) {
			return FAILURE;
		}
	}
	if (request_total > policy->expansion_request) {
		zend_suhosin_measurement measurement = { policy->expansion_request, request_total };
		if (suhosin_ng_violation_status_measured(operations[context->source], "expansion.request_bytes",
				"request_output_bytes_exceeded", false, &measurement)) {
			return FAILURE;
		}
	}
	request->expansion_bytes = request_total;
	return SUCCESS;
}

const char *suhosin_ng_engine_attach(const suhosin_ng_policy *policy)
{
	static const zend_suhosin_call_hooks hooks = {
		sizeof(zend_suhosin_call_hooks), suhosin_ng_select_function, suhosin_ng_check_function,
	};
	static const zend_suhosin_code_hooks code_hooks = {
		sizeof(zend_suhosin_code_hooks), suhosin_ng_check_code,
	};
	static const zend_suhosin_http_hooks http_hooks = {
		sizeof(zend_suhosin_http_hooks), suhosin_ng_check_http, suhosin_ng_throw_http,
	};
	static const zend_suhosin_data_hooks data_hooks = {
		sizeof(zend_suhosin_data_hooks), suhosin_ng_check_data, suhosin_ng_throw_data,
	};
	static const zend_suhosin_http_measured_hooks measured_http = {
		{ sizeof(zend_suhosin_http_measured_hooks), suhosin_ng_check_http, suhosin_ng_throw_http }, 0,
	};
	static const zend_suhosin_data_measured_hooks measured_data = {
		{ sizeof(zend_suhosin_data_measured_hooks), suhosin_ng_check_data, suhosin_ng_throw_data }, 0,
	};
	static const zend_suhosin_resource_hooks resource_hooks = {
		sizeof(zend_suhosin_resource_hooks), suhosin_ng_check_resource,
	};
	static const zend_suhosin_expansion_hooks expansion_hooks = {
		sizeof(zend_suhosin_expansion_hooks), suhosin_ng_charge_expansion,
	};
	const zend_suhosin_api *(*get_api)(uint32_t) = dlsym(RTLD_DEFAULT, "zend_suhosin_get_api");
	const zend_suhosin_api *runtime_base = get_api ? get_api(ZEND_SUHOSIN_RUNTIME_API_VERSION) : NULL;
	const zend_suhosin_runtime_api *runtime_api = NULL;
	if (runtime_base && runtime_base->version == ZEND_SUHOSIN_RUNTIME_API_VERSION
			&& runtime_base->size == sizeof(*runtime_api)
			&& (runtime_base->capabilities & (ZEND_SUHOSIN_CAP_RESOURCE_POLICY | ZEND_SUHOSIN_CAP_EXPANSION_BUDGETS))
				== (ZEND_SUHOSIN_CAP_RESOURCE_POLICY | ZEND_SUHOSIN_CAP_EXPANSION_BUDGETS)) {
		runtime_api = (const zend_suhosin_runtime_api *) runtime_base;
	}
	const zend_suhosin_api *data_base = get_api ? get_api(ZEND_SUHOSIN_DATA_API_VERSION) : NULL;
	const zend_suhosin_data_api *data_api = NULL;
	if (runtime_api) {
		data_api = &runtime_api->data;
	} else if (data_base && data_base->version == ZEND_SUHOSIN_DATA_API_VERSION && data_base->size == sizeof(*data_api)
			&& (data_base->capabilities & (ZEND_SUHOSIN_CAP_DATA_READ | ZEND_SUHOSIN_CAP_DATA_WRITE))
				== (ZEND_SUHOSIN_CAP_DATA_READ | ZEND_SUHOSIN_CAP_DATA_WRITE)) {
		data_api = (const zend_suhosin_data_api *) data_base;
	}
	const zend_suhosin_api *http_base = get_api ? get_api(ZEND_SUHOSIN_HTTP_API_VERSION) : NULL;
	const zend_suhosin_http_api *http_api = NULL;
	if (http_base && http_base->version == ZEND_SUHOSIN_HTTP_API_VERSION && http_base->size == sizeof(*http_api)
			&& (http_base->capabilities & ZEND_SUHOSIN_CAP_HTTP_FORM)) {
		http_api = (const zend_suhosin_http_api *) http_base;
	}
	const zend_suhosin_api *base = get_api ? get_api(ZEND_SUHOSIN_CODE_API_VERSION) : NULL;
	const zend_suhosin_code_api *code_api = NULL;
	if (base && base->version == ZEND_SUHOSIN_CODE_API_VERSION && base->size == sizeof(*code_api)) {
		code_api = (const zend_suhosin_code_api *) base;
	}
	core_api = runtime_api ? runtime_base : data_api ? data_base : http_api ? http_base : code_api ? base
		: get_api ? get_api(ZEND_SUHOSIN_API_VERSION) : NULL;
	if (core_api && !code_api && !http_api && !data_api && (core_api->version != ZEND_SUHOSIN_API_VERSION || core_api->size != sizeof(*core_api))) {
		core_api = NULL;
	}
	p1_registered = false;
	p2_registered = false;
	p3_registered = false;
	p4_registered = false;
	p5_resources_registered = false;
	p5_expansion_registered = false;
	if (!policy->engine) {
		return NULL;
	}
	uint32_t required = ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS | ZEND_SUHOSIN_CAP_CODE_ADMISSION;
	if (!code_api || (core_api->capabilities & required) != required || !core_api->register_calls || !code_api->register_code) {
		return "engine profile requires the P1 and P2 APIs";
	}
	unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE];
	ZEND_ASSERT(sizeof(policy->fingerprint) == sizeof(fingerprint) * 2 + 1);
	for (size_t i = 0; i < sizeof(fingerprint); i++) {
		fingerprint[i] = (suhosin_ng_nibble(policy->fingerprint[i * 2]) << 4)
			| suhosin_ng_nibble(policy->fingerprint[i * 2 + 1]);
	}
	if (core_api->register_calls(&hooks, fingerprint) != SUCCESS) {
		return "could not register engine P1 call policy at startup";
	}
	p1_registered = true;
	if (code_api->register_code(&code_hooks, fingerprint) != SUCCESS) {
		return "could not register engine P2 code policy at startup";
	}
	p2_registered = true;
	if (policy->http.size) {
		if (!http_api || !http_api->register_http) {
			return "http_input requires the P3 form API";
		}
		if (sapi_module.treat_data != php_default_treat_data || sapi_module.input_filter != php_default_input_filter) {
			return "http_input requires the default PHP field parser and input filter";
		}
		if ((policy->http.multipart.enabled || policy->http.raw_bytes[ZEND_SUHOSIN_HTTP_POST] != UINT64_MAX
				|| (policy->http.field_sources & (1u << ZEND_SUHOSIN_HTTP_POST)))
				&& zend_ini_bool_literal("session.upload_progress.enabled")) {
			return "http_input POST limits require session.upload_progress.enabled=0";
		}
		if (http_api->register_http(&policy->http, &measured_http.base, fingerprint) != SUCCESS
				&& http_api->register_http(&policy->http, &http_hooks, fingerprint) != SUCCESS) {
			return "could not register engine P3 form policy at startup";
		}
		p3_registered = true;
	}
	if (policy->data.size) {
		if (!data_api || !data_api->register_data) {
			return "unserialize.native_parser requires the P4 data read and commit API";
		}
		if (data_api->register_data(&policy->data, &measured_data.base, fingerprint) != SUCCESS
				&& data_api->register_data(&policy->data, &data_hooks, fingerprint) != SUCCESS) {
			return "could not register engine P4 data policy at startup";
		}
		p4_registered = true;
	}
	if (policy->runtime_policy) {
		if (!runtime_api || !runtime_api->register_resources || !runtime_api->register_expansion) {
			return "resources and expansion require the P5 runtime API";
		}
		if (runtime_api->register_resources(&resource_hooks, fingerprint) != SUCCESS) {
			return "could not register engine P5 resource policy at startup";
		}
		p5_resources_registered = true;
		if (policy->expansion_policy) {
			if (runtime_api->register_expansion(&expansion_hooks, fingerprint) != SUCCESS) {
				return "could not register engine P5 expansion policy at startup";
			}
			p5_expansion_registered = true;
		}
	}
	return NULL;
}

void suhosin_ng_engine_info(void)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	const char *mode = policy->observe ? "observe only" : "enforced";
	char version[sizeof("4294967295")];
	if (core_api) {
		snprintf(version, sizeof(version), "%" PRIu32, core_api->version);
	}
	php_info_print_table_row(2, "Patch API", core_api ? version : "none");
	if (p1_registered) {
		php_info_print_table_row(2, "P1 call mediation", mode);
		if (policy->max_call_depth) {
			php_info_print_table_row(2, "P1 PHP call depth", mode);
		}
	}
	if (p2_registered) {
		php_info_print_table_row(2, "P2 code admission", mode);
	}
	if (p3_registered) {
		php_info_print_table_row(2, "P3 HTTP form budgets", mode);
		if (policy->http.multipart.enabled) {
			php_info_print_table_row(2, "P3 Multipart parser budgets", mode);
		}
	}
	if (p4_registered) {
		php_info_print_table_row(2, "P4 native data reads", mode);
		php_info_print_table_row(2, "P4 session commits", mode);
	}
	if (p5_resources_registered) {
		php_info_print_table_row(2, "P5 resource policy", mode);
	}
	if (p5_expansion_registered) {
		php_info_print_table_row(2, "P5 expansion budgets", mode);
	}
}
