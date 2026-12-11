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

#ifndef ZEND_SUHOSIN_H
#define ZEND_SUHOSIN_H

#include "zend_suhosin_abi.h"

ZEND_API const zend_suhosin_api *zend_suhosin_get_api(uint32_t version);
ZEND_API bool zend_suhosin_calls_active(void);
ZEND_API bool zend_suhosin_code_active(void);
const zend_suhosin_http_limits *zend_suhosin_http_policy(void);
const zend_suhosin_data_limits *zend_suhosin_data_policy(void);
bool zend_suhosin_data_check(const zend_suhosin_data_context *context);
bool zend_suhosin_data_check_measured(const zend_suhosin_data_context *context,
	const zend_suhosin_measurement *measurement);
void zend_suhosin_data_throw(const zend_suhosin_data_context *context);
ZEND_API bool zend_suhosin_resource_check(zend_suhosin_resource_operation operation,
	const char *resource, size_t resource_length);
ZEND_API bool zend_suhosin_expansion_charge(zend_suhosin_expansion_source source,
	uint64_t *operation_bytes, uint64_t added_bytes);
bool zend_suhosin_http_check(const zend_suhosin_http_context *context);
bool zend_suhosin_http_check_measured(const zend_suhosin_http_context *context,
	const zend_suhosin_measurement *measurement);
void zend_suhosin_http_throw(const zend_suhosin_http_context *context);
ZEND_API bool zend_suhosin_code_check(zend_suhosin_code_phase phase, uint32_t flags,
	const zend_string *filename, const zend_file_handle *file);

static zend_always_inline bool zend_suhosin_code_request(
	const zend_string *filename, const zend_file_handle *file, uint32_t flags)
{
	return EXPECTED(!zend_suhosin_code_active())
		|| zend_suhosin_code_check(ZEND_SUHOSIN_FILE_REQUEST, flags, filename, file);
}

static zend_always_inline zend_op_array *zend_suhosin_compile_file(zend_file_handle *file, int type)
{
	if (!zend_suhosin_code_request(file->filename, file, 0)) {
		return NULL;
	}
	return zend_compile_file(file, type);
}
ZEND_API void zend_suhosin_discard_pending_call(zend_execute_data *call);

void zend_suhosin_begin_registration(void);
void zend_suhosin_finish_registration(void);
void zend_suhosin_mark_function(zend_function *function);
bool zend_suhosin_check(const zend_execute_data *call, const zend_execute_data *caller,
	zend_suhosin_call_phase phase);

static zend_always_inline bool zend_suhosin_function_marked(const zend_function *function)
{
	return (function->common.fn_flags2 & ZEND_ACC2_SUHOSIN_CALL) != 0;
}

static zend_always_inline bool zend_suhosin_name_marked(zend_string *lcname)
{
	if (EXPECTED(!zend_suhosin_calls_active())) {
		return false;
	}
	const zend_function *function = zend_hash_find_ptr(CG(function_table), lcname);
	return function && zend_suhosin_function_marked(function);
}

static zend_always_inline bool zend_suhosin_name_marked_ex(const char *lcname, size_t length)
{
	if (EXPECTED(!zend_suhosin_calls_active())) {
		return false;
	}
	const zend_function *function = zend_hash_str_find_ptr(CG(function_table), lcname, length);
	return function && zend_suhosin_function_marked(function);
}

static zend_always_inline bool zend_suhosin_enter(const zend_execute_data *call, const zend_execute_data *caller)
{
	return EXPECTED(!zend_suhosin_function_marked(call->func))
		|| (call->func->common.fn_flags & ZEND_ACC_GENERATOR)
		|| zend_suhosin_check(call, caller, ZEND_SUHOSIN_CALL_ENTER);
}

#endif
