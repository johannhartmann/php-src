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
#include "main/php_variables.h"
#include "main/rfc1867.h"

static unsigned int (*original_filter)(int, const char *, char **, size_t, size_t *);
static zend_result (*original_multipart)(unsigned int, void *, void **);
static zif_handler original_parse;
static bool multipart_installed;

static bool suhosin_ng_charge(uint64_t *total, size_t length, uint64_t limit)
{
	if (length > UINT64_MAX - *total) {
		*total = UINT64_MAX;
		return false;
	}
	*total += length;
	return *total <= limit;
}

static suhosin_ng_form_attempt *suhosin_ng_current_attempt(void)
{
	suhosin_ng_request *request = suhosin_ng_active_request();
	return request->explicit_form_active ? &request->explicit_form : &request->initial_form;
}

static bool suhosin_ng_reject_http(suhosin_ng_form_attempt *attempt, zend_suhosin_http_source source,
	zend_suhosin_http_reason reason, const zend_suhosin_measurement *measurement)
{
	if (attempt->denial.size) {
		return true;
	}
	zend_suhosin_http_context context = {
		sizeof(context), source, reason, suhosin_ng_active_request()->explicit_form_active,
	};
	if (!suhosin_ng_check_http_measured(&context, measurement) && reason != ZEND_SUHOSIN_HTTP_INTERNAL) {
		return false;
	}
	attempt->denial = context;
	return true;
}

static bool suhosin_ng_reject_http_measured(suhosin_ng_form_attempt *attempt, zend_suhosin_http_source source,
	zend_suhosin_http_reason reason, uint64_t limit, uint64_t observed)
{
	const zend_suhosin_measurement measurement = { limit, observed };
	return suhosin_ng_reject_http(attempt, source, reason, &measurement);
}

static SAPI_INPUT_FILTER_FUNC(suhosin_ng_input_filter)
{
	zend_suhosin_http_source source;
	switch (arg) {
		case PARSE_GET: source = ZEND_SUHOSIN_HTTP_QUERY; break;
		case PARSE_COOKIE: source = ZEND_SUHOSIN_HTTP_COOKIE; break;
		case PARSE_POST: source = ZEND_SUHOSIN_HTTP_POST; break;
		default: return original_filter(arg, var, val, val_len, new_val_len);
	}

	const zend_suhosin_http_limits *http = &suhosin_ng_active_policy()->http;
	suhosin_ng_form_attempt *attempt = suhosin_ng_current_attempt();
	if (attempt->denial.size) {
		return 0;
	}
	size_t name_len = strlen(var);
	if (source == ZEND_SUHOSIN_HTTP_POST && attempt->multipart && http->multipart.enabled
			&& name_len > http->multipart.field_name_bytes
			&& suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_PART_NAME_BYTES,
				http->multipart.field_name_bytes, name_len)) {
		return 0;
	}
	if (http->field_sources & (1u << source)) {
		const zend_suhosin_http_fields *limits = &http->fields[source];
		if (!suhosin_ng_charge(&attempt->fields[source], 1, limits->fields)
				&& suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_FIELDS,
					limits->fields, attempt->fields[source])) {
			return 0;
		}
		if (name_len > limits->name_bytes && suhosin_ng_reject_http_measured(attempt, source,
				ZEND_SUHOSIN_HTTP_NAME_BYTES, limits->name_bytes, name_len)) {
			return 0;
		}
		if (val_len > limits->value_bytes && suhosin_ng_reject_http_measured(attempt, source,
				ZEND_SUHOSIN_HTTP_VALUE_BYTES, limits->value_bytes, val_len)) {
			return 0;
		}
		bool name_ok = suhosin_ng_charge(&attempt->decoded[source], name_len, limits->decoded_bytes);
		bool value_ok = suhosin_ng_charge(&attempt->decoded[source], val_len, limits->decoded_bytes);
		if ((!name_ok || !value_ok) && suhosin_ng_reject_http_measured(attempt, source,
				ZEND_SUHOSIN_HTTP_DECODED_BYTES, limits->decoded_bytes, attempt->decoded[source])) {
			return 0;
		}
	}
	return original_filter(arg, var, val, val_len, new_val_len);
}

static zend_result suhosin_ng_multipart_event(unsigned int event, void *data, void **extra)
{
	suhosin_ng_form_attempt *attempt = suhosin_ng_current_attempt();
	const zend_suhosin_http_multipart *limits = &suhosin_ng_active_policy()->http.multipart;
	const zend_suhosin_http_source source = ZEND_SUHOSIN_HTTP_POST;

	if (event == MULTIPART_EVENT_START) {
		attempt->multipart = true;
		attempt->multipart_delegated = false;
		if (attempt->denial.size || (zend_ini_bool_literal("session.upload_progress.enabled")
				&& suhosin_ng_reject_http(attempt, source, ZEND_SUHOSIN_HTTP_INTERNAL, NULL))) {
			return FAILURE;
		}
		attempt->multipart_delegated = true;
	} else if (event == MULTIPART_EVENT_END) {
		attempt->multipart = false;
		if (!attempt->multipart_delegated) {
			return SUCCESS;
		}
		attempt->multipart_delegated = false;
	} else if (event != MULTIPART_EVENT_FILE_END) {
		if (attempt->denial.size) {
			return FAILURE;
		}
		if (event == MULTIPART_EVENT_FILE_START) {
			multipart_event_file_start *file = data;
			attempt->file_bytes = 0;
			if (!suhosin_ng_charge(&attempt->files, 1, limits->files)
					&& suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_FILES,
						limits->files, attempt->files)) {
				return FAILURE;
			}
			size_t name_length = strlen(file->name);
			if (name_length > limits->field_name_bytes
					&& suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_PART_NAME_BYTES,
						limits->field_name_bytes, name_length)) {
				return FAILURE;
			}
			size_t file_length = strlen(*file->filename);
			if (file_length > limits->filename_bytes
					&& suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_FILENAME_BYTES,
						limits->filename_bytes, file_length)) {
				return FAILURE;
			}
		} else if (event == MULTIPART_EVENT_FILE_DATA) {
			multipart_event_file_data *file = data;
			bool file_ok = suhosin_ng_charge(&attempt->file_bytes, file->length, limits->file_bytes);
			bool total_ok = suhosin_ng_charge(&attempt->total_file_bytes, file->length, limits->files_total_bytes);
			if ((!file_ok && suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_FILE_BYTES,
						limits->file_bytes, attempt->file_bytes))
					|| (!total_ok && suhosin_ng_reject_http_measured(attempt, source, ZEND_SUHOSIN_HTTP_FILES_BYTES,
						limits->files_total_bytes, attempt->total_file_bytes))) {
				return FAILURE;
			}
		}
	}
	return original_multipart ? original_multipart(event, data, extra) : SUCCESS;
}

static void suhosin_ng_finish_uploads(HashTable *previous, bool discard)
{
	HashTable *uploads = SG(rfc1867_uploaded_files);
	if (discard) {
		if (uploads) {
			destroy_uploaded_files_hash();
		}
	} else if (!previous) {
		return;
	} else if (uploads) {
		zval *entry;
		ZEND_HASH_MAP_FOREACH_VAL(uploads, entry) {
			zend_string *filename = Z_STR_P(entry);
			if (zend_hash_add_ptr(previous, filename, filename)) {
				zend_string_addref(filename);
			}
		} ZEND_HASH_FOREACH_END();
		zend_hash_destroy(uploads);
		FREE_HASHTABLE(uploads);
	}
	SG(rfc1867_uploaded_files) = previous;
}

static ZEND_NAMED_FUNCTION(suhosin_ng_request_parse_body)
{
	suhosin_ng_request *request = suhosin_ng_active_request();
	bool was_explicit = request->explicit_form_active;
	suhosin_ng_form_attempt previous = request->explicit_form;
	HashTable *previous_uploads = SG(rfc1867_uploaded_files);
	request->explicit_form = (suhosin_ng_form_attempt) { 0 };
	request->explicit_form_active = true;
	/* PHP can keep the earlier upload table across parses. A denied attempt
	 * must not remove earlier files or retain newly created ones. */
	SG(rfc1867_uploaded_files) = NULL;

	zend_try {
		original_parse(INTERNAL_FUNCTION_PARAM_PASSTHRU);
	} zend_catch {
		request->explicit_form = previous;
		request->explicit_form_active = was_explicit;
		suhosin_ng_finish_uploads(previous_uploads, true);
		zend_bailout();
	} zend_end_try();

	zend_suhosin_http_context denial = request->explicit_form.denial;
	request->explicit_form = previous;
	request->explicit_form_active = was_explicit;
	suhosin_ng_finish_uploads(previous_uploads, denial.size != 0);
	if (denial.size) {
		zval_ptr_dtor(return_value);
		ZVAL_UNDEF(return_value);
		if (!EG(exception)) {
			suhosin_ng_throw_http(&denial);
		}
		RETURN_THROWS();
	}
}

const char *suhosin_ng_http_install(const suhosin_ng_policy *policy)
{
	if (policy->engine || !policy->http.size) {
		return NULL;
	}
	if (sapi_module.treat_data != php_default_treat_data || !sapi_module.input_filter) {
		return "http_input requires a compatible SAPI parser and input filter";
	}
	bool post = policy->http.multipart.enabled || (policy->http.field_sources & (1u << ZEND_SUHOSIN_HTTP_POST));
	if (post && zend_ini_bool_literal("session.upload_progress.enabled")) {
		return "http_input POST limits require session.upload_progress.enabled=0";
	}
	if (post) {
		zend_function *parse = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("request_parse_body"));
		if (!parse || parse->type != ZEND_INTERNAL_FUNCTION || parse->internal_function.frameless_function_infos) {
			return "unavailable request_parse_body adapter";
		}
		original_parse = parse->internal_function.handler;
		parse->internal_function.handler = suhosin_ng_request_parse_body;
		original_multipart = php_rfc1867_callback;
		multipart_installed = true;
		php_rfc1867_callback = suhosin_ng_multipart_event;
	}
	original_filter = sapi_module.input_filter;
	sapi_module.input_filter = suhosin_ng_input_filter;
	return NULL;
}

void suhosin_ng_http_verify(void)
{
	if (!original_filter) {
		return;
	}
	if (sapi_module.treat_data != php_default_treat_data || sapi_module.input_filter != suhosin_ng_input_filter
			|| (multipart_installed && php_rfc1867_callback != suhosin_ng_multipart_event)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: HTTP parser hooks replaced");
	}
	if (original_parse) {
		zend_function *parse = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("request_parse_body"));
		if (!parse || parse->type != ZEND_INTERNAL_FUNCTION
				|| parse->internal_function.handler != suhosin_ng_request_parse_body) {
			zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: request_parse_body adapter replaced");
		}
	}
}

void suhosin_ng_http_restore(void)
{
	if (sapi_module.input_filter == suhosin_ng_input_filter) {
		sapi_module.input_filter = original_filter;
	}
	if (php_rfc1867_callback == suhosin_ng_multipart_event) {
		php_rfc1867_callback = original_multipart;
	}
	if (original_parse) {
		zend_function *parse = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("request_parse_body"));
		if (parse && parse->type == ZEND_INTERNAL_FUNCTION && parse->internal_function.handler == suhosin_ng_request_parse_body) {
			parse->internal_function.handler = original_parse;
		}
	}
	original_filter = NULL;
	original_parse = NULL;
	original_multipart = NULL;
	multipart_installed = false;
}

bool suhosin_ng_initial_input_denied(void)
{
	return original_filter && suhosin_ng_active_request()->initial_form.denial.size != 0;
}

void suhosin_ng_http_request_headers(void)
{
	if (suhosin_ng_initial_input_denied()) {
		const zend_suhosin_http_context *denial = &suhosin_ng_active_request()->initial_form.denial;
		SG(sapi_headers).http_response_code = denial->reason == ZEND_SUHOSIN_HTTP_INTERNAL ? 500 : 413;
	}
}

void suhosin_ng_http_info(void)
{
	if (original_filter) {
		const suhosin_ng_policy *policy = suhosin_ng_active_policy();
		const char *mode = policy->observe ? "observe only" : "enforced";
		php_info_print_table_row(2, "SAPI HTTP field adapter", mode);
		if (policy->http.multipart.enabled) {
			php_info_print_table_row(2, "Multipart upload event adapter", mode);
		}
	}
}
