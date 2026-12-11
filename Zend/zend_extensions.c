/*
   +----------------------------------------------------------------------+
   | Zend Engine                                                          |
   +----------------------------------------------------------------------+
   | Copyright © Zend Technologies Ltd., a subsidiary company of          |
   |     Perforce Software, Inc., and Contributors.                       |
   +----------------------------------------------------------------------+
   | This source file is subject to the Modified BSD License that is      |
   | bundled with this package in the file LICENSE, and is available      |
   | through the World Wide Web at <https://www.php.net/license/>.        |
   |                                                                      |
   | SPDX-License-Identifier: BSD-3-Clause                                |
   +----------------------------------------------------------------------+
   | Authors: Andi Gutmans <andi@php.net>                                 |
   |          Zeev Suraski <zeev@php.net>                                 |
   +----------------------------------------------------------------------+
*/

#include "zend_extensions.h"
#include "zend_suhosin.h"
#include "zend_system_id.h"
#include "zend_exceptions.h"
#include "zend_system_id.h"

ZEND_API zend_llist zend_extensions;
ZEND_API uint32_t zend_extension_flags = 0;
ZEND_API int zend_op_array_extension_handles = 0;
ZEND_API int zend_internal_function_extension_handles = 0;
static int last_resource_number;

zend_result zend_load_extension(const char *path)
{
#if ZEND_EXTENSIONS_SUPPORT
	DL_HANDLE handle;

	handle = DL_LOAD(path);
	if (!handle) {
#ifndef ZEND_WIN32
		fprintf(stderr, "Failed loading %s:  %s\n", path, DL_ERROR());
#else
		fprintf(stderr, "Failed loading %s\n", path);
		/* See http://support.microsoft.com/kb/190351 */
		fflush(stderr);
#endif
		return FAILURE;
	}
#ifdef ZEND_WIN32
	char *err;
	if (!php_win32_image_compatible(handle, &err)) {
		zend_error(E_CORE_WARNING, "%s", err);
		return FAILURE;
	}
#endif
	return zend_load_extension_handle(handle, path);
#else
	fprintf(stderr, "Extensions are not supported on this platform.\n");
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
	fflush(stderr);
#endif
	return FAILURE;
#endif
}

zend_result zend_load_extension_handle(DL_HANDLE handle, const char *path)
{
#if ZEND_EXTENSIONS_SUPPORT
	zend_extension *new_extension;

	const zend_extension_version_info *extension_version_info = (const zend_extension_version_info *) DL_FETCH_SYMBOL(handle, "extension_version_info");
	if (!extension_version_info) {
		extension_version_info = (const zend_extension_version_info *) DL_FETCH_SYMBOL(handle, "_extension_version_info");
	}
	new_extension = (zend_extension *) DL_FETCH_SYMBOL(handle, "zend_extension_entry");
	if (!new_extension) {
		new_extension = (zend_extension *) DL_FETCH_SYMBOL(handle, "_zend_extension_entry");
	}
	if (!extension_version_info || !new_extension) {
		fprintf(stderr, "%s doesn't appear to be a valid Zend extension\n", path);
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
		fflush(stderr);
#endif
		DL_UNLOAD(handle);
		return FAILURE;
	}

	/* allow extension to proclaim compatibility with any Zend version */
	if (extension_version_info->zend_extension_api_no != ZEND_EXTENSION_API_NO &&(!new_extension->api_no_check || new_extension->api_no_check(ZEND_EXTENSION_API_NO) != SUCCESS)) {
		if (extension_version_info->zend_extension_api_no > ZEND_EXTENSION_API_NO) {
			fprintf(stderr, "%s requires Zend Engine API version %d.\n"
					"The Zend Engine API version %d which is installed, is outdated.\n\n",
					new_extension->name,
					extension_version_info->zend_extension_api_no,
					ZEND_EXTENSION_API_NO);
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
			fflush(stderr);
#endif
			DL_UNLOAD(handle);
			return FAILURE;
		} else if (extension_version_info->zend_extension_api_no < ZEND_EXTENSION_API_NO) {
			fprintf(stderr, "%s requires Zend Engine API version %d.\n"
					"The Zend Engine API version %d which is installed, is newer.\n"
					"Contact %s at %s for a later version of %s.\n\n",
					new_extension->name,
					extension_version_info->zend_extension_api_no,
					ZEND_EXTENSION_API_NO,
					new_extension->author,
					new_extension->URL,
					new_extension->name);
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
			fflush(stderr);
#endif
			DL_UNLOAD(handle);
			return FAILURE;
		}
	} else if (strcmp(ZEND_EXTENSION_BUILD_ID, extension_version_info->build_id) &&
	           (!new_extension->build_id_check || new_extension->build_id_check(ZEND_EXTENSION_BUILD_ID) != SUCCESS)) {
		fprintf(stderr, "Cannot load %s - it was built with configuration %s, whereas running engine is %s\n",
					new_extension->name, extension_version_info->build_id, ZEND_EXTENSION_BUILD_ID);
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
		fflush(stderr);
#endif
		DL_UNLOAD(handle);
		return FAILURE;
	} else if (zend_get_extension(new_extension->name)) {
		fprintf(stderr, "Cannot load %s - it was already loaded\n", new_extension->name);
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
		fflush(stderr);
#endif
		DL_UNLOAD(handle);
		return FAILURE;
	}

	zend_register_extension(new_extension, handle);
	return SUCCESS;
#else
	fprintf(stderr, "Extensions are not supported on this platform.\n");
/* See http://support.microsoft.com/kb/190351 */
#ifdef ZEND_WIN32
	fflush(stderr);
#endif
	return FAILURE;
#endif
}


void zend_register_extension(zend_extension *new_extension, DL_HANDLE handle)
{
#if ZEND_EXTENSIONS_SUPPORT
	zend_extension extension;

	extension = *new_extension;
	extension.handle = handle;

	zend_extension_dispatch_message(ZEND_EXTMSG_NEW_EXTENSION, &extension);

	zend_llist_add_element(&zend_extensions, &extension);

	if (extension.op_array_ctor) {
		zend_extension_flags |= ZEND_EXTENSIONS_HAVE_OP_ARRAY_CTOR;
	}
	if (extension.op_array_dtor) {
		zend_extension_flags |= ZEND_EXTENSIONS_HAVE_OP_ARRAY_DTOR;
	}
	if (extension.op_array_handler) {
		zend_extension_flags |= ZEND_EXTENSIONS_HAVE_OP_ARRAY_HANDLER;
	}
	if (extension.op_array_persist_calc) {
		zend_extension_flags |= ZEND_EXTENSIONS_HAVE_OP_ARRAY_PERSIST_CALC;
	}
	if (extension.op_array_persist) {
		zend_extension_flags |= ZEND_EXTENSIONS_HAVE_OP_ARRAY_PERSIST;
	}
	/*fprintf(stderr, "Loaded %s, version %s\n", extension.name, extension.version);*/
#endif
}


static void zend_extension_shutdown(zend_extension *extension)
{
#if ZEND_EXTENSIONS_SUPPORT
	if (extension->shutdown) {
		extension->shutdown(extension);
	}
#endif
}

/* int return due to zend linked list API */
static int zend_extension_startup(zend_extension *extension)
{
#if ZEND_EXTENSIONS_SUPPORT
	if (extension->startup) {
		if (extension->startup(extension)!=SUCCESS) {
			return 1;
		}
		zend_append_version_info(extension);
	}
#endif
	return 0;
}


void zend_startup_extensions_mechanism(void)
{
	/* Startup extensions mechanism */
	zend_llist_init(&zend_extensions, sizeof(zend_extension), (void (*)(void *)) zend_extension_dtor, 1);
	zend_op_array_extension_handles = 0;
	zend_internal_function_extension_handles = 0;
	last_resource_number = 0;
}


void zend_startup_extensions(void)
{
	zend_llist_apply_with_del(&zend_extensions, (int (*)(void *)) zend_extension_startup);
}

static zend_suhosin_call_hooks suhosin_calls;
static zend_suhosin_code_hooks suhosin_code;
static zend_suhosin_http_hooks suhosin_http;
static zend_suhosin_http_limits suhosin_http_limits;
static zend_suhosin_data_hooks suhosin_data;
static zend_suhosin_data_limits suhosin_data_limits;
static zend_suhosin_resource_hooks suhosin_resources;
static zend_suhosin_expansion_hooks suhosin_expansion;
static bool suhosin_registration_open;

static zend_result zend_suhosin_register_calls(const zend_suhosin_call_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_calls.check || !hooks || hooks->size != sizeof(*hooks)
			|| !hooks->select || !hooks->check || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "call-gate-v1", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_calls = *hooks;
	return SUCCESS;
}

static zend_result zend_suhosin_register_code(const zend_suhosin_code_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_code.check || !hooks || hooks->size != sizeof(*hooks)
			|| !hooks->check || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "code-admission-v2", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_code = *hooks;
	return SUCCESS;
}

static zend_result zend_suhosin_register_http(const zend_suhosin_http_limits *limits,
	const zend_suhosin_http_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_http.check || !limits || limits->size != sizeof(*limits)
			|| !hooks || (hooks->size != sizeof(*hooks) && (hooks->size != sizeof(zend_suhosin_http_measured_hooks)
				|| ((const zend_suhosin_http_measured_hooks *) hooks)->reserved))
			|| !hooks->check || !hooks->throw_rejection || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "http-form-v3", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_http = *hooks;
	suhosin_http_limits = *limits;
	return SUCCESS;
}

const zend_suhosin_http_limits *zend_suhosin_http_policy(void)
{
	return suhosin_http.check ? &suhosin_http_limits : NULL;
}

bool zend_suhosin_http_check_measured(const zend_suhosin_http_context *context,
	const zend_suhosin_measurement *measurement)
{
	if (measurement && suhosin_http.size == sizeof(zend_suhosin_http_measured_hooks)) {
		zend_suhosin_http_measured_context measured = { *context, *measurement };
		measured.base.size = sizeof(measured);
		return suhosin_http.check(&measured.base);
	}
	return zend_suhosin_http_check(context);
}

bool zend_suhosin_http_check(const zend_suhosin_http_context *context)
{
	return suhosin_http.check(context);
}

void zend_suhosin_http_throw(const zend_suhosin_http_context *context)
{
	suhosin_http.throw_rejection(context);
	if (!EG(exception)) {
		zend_throw_error(NULL, "PHP input denied by the registered HTTP policy");
	}
}

static zend_result zend_suhosin_register_data(const zend_suhosin_data_limits *limits,
	const zend_suhosin_data_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_data.check || !limits || limits->size != sizeof(*limits)
			|| !hooks || (hooks->size != sizeof(*hooks) && (hooks->size != sizeof(zend_suhosin_data_measured_hooks)
				|| ((const zend_suhosin_data_measured_hooks *) hooks)->reserved))
			|| !hooks->check || !hooks->throw_rejection || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "native-data-v4", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_data = *hooks;
	suhosin_data_limits = *limits;
	return SUCCESS;
}

static zend_result zend_suhosin_register_resources(const zend_suhosin_resource_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_resources.check || !hooks
			|| hooks->size != sizeof(*hooks) || !hooks->check || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "resource-policy-v5", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_resources = *hooks;
	return SUCCESS;
}

static zend_result zend_suhosin_register_expansion(const zend_suhosin_expansion_hooks *hooks,
	const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE])
{
	if (!suhosin_registration_open || suhosin_expansion.charge || !hooks
			|| hooks->size != sizeof(*hooks) || !hooks->charge || !fingerprint) {
		return FAILURE;
	}
	if (zend_add_system_entropy("suhosin-ng", "expansion-budgets-v5", fingerprint,
			ZEND_SUHOSIN_FINGERPRINT_SIZE) != SUCCESS) {
		return FAILURE;
	}
	suhosin_expansion = *hooks;
	return SUCCESS;
}

ZEND_API bool zend_suhosin_resource_check(zend_suhosin_resource_operation operation,
	const char *resource, size_t resource_length)
{
	if (!suhosin_resources.check) {
		return true;
	}
	const zend_suhosin_resource_context context = {
		sizeof(context), operation, resource, resource_length,
	};
	return suhosin_resources.check(&context) == SUCCESS;
}

ZEND_API bool zend_suhosin_expansion_charge(zend_suhosin_expansion_source source,
	uint64_t *operation_bytes, uint64_t added_bytes)
{
	if (UNEXPECTED(UINT64_MAX - *operation_bytes < added_bytes)) {
		return false;
	}
	uint64_t total = *operation_bytes + added_bytes;
	if (suhosin_expansion.charge) {
		const zend_suhosin_expansion_context context = {
			sizeof(context), source, total, added_bytes,
		};
		if (suhosin_expansion.charge(&context) != SUCCESS) {
			return false;
		}
	}
	*operation_bytes = total;
	return true;
}

const zend_suhosin_data_limits *zend_suhosin_data_policy(void)
{
	return suhosin_data.check ? &suhosin_data_limits : NULL;
}

bool zend_suhosin_data_check_measured(const zend_suhosin_data_context *context,
	const zend_suhosin_measurement *measurement)
{
	if (measurement && suhosin_data.size == sizeof(zend_suhosin_data_measured_hooks)) {
		zend_suhosin_data_measured_context measured = { *context, *measurement };
		measured.base.size = sizeof(measured);
		return suhosin_data.check(&measured.base);
	}
	return zend_suhosin_data_check(context);
}

bool zend_suhosin_data_check(const zend_suhosin_data_context *context)
{
	return suhosin_data.check(context);
}

void zend_suhosin_data_throw(const zend_suhosin_data_context *context)
{
	suhosin_data.throw_rejection(context);
	if (!EG(exception)) {
		zend_throw_error(NULL, "PHP data operation denied by the registered policy");
	}
}

ZEND_API const zend_suhosin_api *zend_suhosin_get_api(uint32_t version)
{
	static const zend_suhosin_api api = {
		ZEND_SUHOSIN_API_VERSION,
		sizeof(zend_suhosin_api),
		ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS,
		zend_suhosin_register_calls,
	};
	static const zend_suhosin_code_api code_api = {
		{
			ZEND_SUHOSIN_CODE_API_VERSION,
			sizeof(zend_suhosin_code_api),
			ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS | ZEND_SUHOSIN_CAP_CODE_ADMISSION,
			zend_suhosin_register_calls,
		},
		zend_suhosin_register_code,
	};
	static const zend_suhosin_http_api http_api = {
		{
			{
				ZEND_SUHOSIN_HTTP_API_VERSION,
				sizeof(zend_suhosin_http_api),
				ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS
					| ZEND_SUHOSIN_CAP_CODE_ADMISSION | ZEND_SUHOSIN_CAP_HTTP_FORM,
				zend_suhosin_register_calls,
			},
			zend_suhosin_register_code,
		},
		zend_suhosin_register_http,
	};
	static const zend_suhosin_data_api data_api = {
		{
			{
				{
					ZEND_SUHOSIN_DATA_API_VERSION,
					sizeof(zend_suhosin_data_api),
					ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS
						| ZEND_SUHOSIN_CAP_CODE_ADMISSION | ZEND_SUHOSIN_CAP_HTTP_FORM
						| ZEND_SUHOSIN_CAP_DATA_READ | ZEND_SUHOSIN_CAP_DATA_WRITE,
					zend_suhosin_register_calls,
				},
				zend_suhosin_register_code,
			},
			zend_suhosin_register_http,
		},
		zend_suhosin_register_data,
	};
	static const zend_suhosin_runtime_api runtime_api = {
		{
			{
				{
					{
						ZEND_SUHOSIN_RUNTIME_API_VERSION,
						sizeof(zend_suhosin_runtime_api),
						ZEND_SUHOSIN_CAP_INTERPRETER_CALLS | ZEND_SUHOSIN_CAP_JIT_CALLS
							| ZEND_SUHOSIN_CAP_CODE_ADMISSION | ZEND_SUHOSIN_CAP_HTTP_FORM
							| ZEND_SUHOSIN_CAP_DATA_READ | ZEND_SUHOSIN_CAP_DATA_WRITE
							| ZEND_SUHOSIN_CAP_RESOURCE_POLICY | ZEND_SUHOSIN_CAP_EXPANSION_BUDGETS,
						zend_suhosin_register_calls,
					},
					zend_suhosin_register_code,
				},
				zend_suhosin_register_http,
			},
			zend_suhosin_register_data,
		},
		zend_suhosin_register_resources,
		zend_suhosin_register_expansion,
	};
	if (version == runtime_api.data.http.code.base.version) {
		return &runtime_api.data.http.code.base;
	}
	if (version == data_api.http.code.base.version) {
		return &data_api.http.code.base;
	}
	if (version == http_api.code.base.version) {
		return &http_api.code.base;
	}
	if (version == code_api.base.version) {
		return &code_api.base;
	}
	return version == api.version ? &api : NULL;
}

ZEND_API bool zend_suhosin_calls_active(void)
{
	return suhosin_calls.check != NULL;
}

ZEND_API bool zend_suhosin_code_active(void)
{
	return suhosin_code.check != NULL;
}

ZEND_API bool zend_suhosin_code_check(zend_suhosin_code_phase phase, uint32_t flags,
	const zend_string *filename, const zend_file_handle *file)
{
	if (!suhosin_code.check) {
		return true;
	}
	if (CG(compiler_options) & ZEND_COMPILE_PRELOAD) {
		flags |= ZEND_SUHOSIN_CODE_PRELOAD;
	}
	if (CG(compiler_options) & ZEND_COMPILE_WITHOUT_EXECUTION) {
		flags |= ZEND_SUHOSIN_CODE_PRECOMPILE;
	}
	if (file && file->primary_script) {
		flags |= ZEND_SUHOSIN_CODE_PRIMARY;
	}
	const zend_suhosin_code_context context = { sizeof(context), phase, flags, filename, file };
	const zend_object *pending = EG(exception);
	if (suhosin_code.check(&context) == SUCCESS && EG(exception) == pending) {
		return true;
	}
	if (!EG(exception) || EG(exception) == pending) {
		if (!(flags & ZEND_SUHOSIN_CODE_SAPI_OPEN)) {
			zend_throw_error(NULL, "PHP code entry denied by the registered code policy");
		}
	}
	return false;
}

void zend_suhosin_begin_registration(void)
{
	suhosin_expansion = (zend_suhosin_expansion_hooks) { 0 };
	suhosin_resources = (zend_suhosin_resource_hooks) { 0 };
	suhosin_data = (zend_suhosin_data_hooks) { 0 };
	suhosin_http = (zend_suhosin_http_hooks) { 0 };
	suhosin_code = (zend_suhosin_code_hooks) { 0 };
	suhosin_calls = (zend_suhosin_call_hooks) { 0 };
	suhosin_registration_open = true;
}

void zend_suhosin_mark_function(zend_function *function)
{
	if (suhosin_calls.select && function->common.function_name && !zend_suhosin_function_marked(function)) {
		uint32_t selector = suhosin_calls.select(function);
		if (UNEXPECTED(selector > ZEND_SUHOSIN_MAX_CALL_SELECTOR)) {
			zend_error_noreturn(E_CORE_ERROR, "Registered PHP call policy returned an invalid selector");
		}
		if (selector) {
			function->common.fn_flags2 |= ZEND_ACC2_SUHOSIN_CALL | (selector << ZEND_ACC2_SUHOSIN_SELECTOR_SHIFT);
		}
	}
}

void zend_suhosin_finish_registration(void)
{
	suhosin_registration_open = false;
	if (!zend_suhosin_calls_active()) {
		return;
	}
	zend_function *function;
	ZEND_HASH_MAP_FOREACH_PTR(CG(function_table), function) {
		zend_suhosin_mark_function(function);
	} ZEND_HASH_FOREACH_END();
	zend_class_entry *ce;
	ZEND_HASH_MAP_FOREACH_PTR(CG(class_table), ce) {
		ZEND_HASH_MAP_FOREACH_PTR(&ce->function_table, function) {
			zend_suhosin_mark_function(function);
		} ZEND_HASH_FOREACH_END();
	} ZEND_HASH_FOREACH_END();
}

bool zend_suhosin_check(const zend_execute_data *call, const zend_execute_data *caller,
	zend_suhosin_call_phase phase)
{
	uint32_t selector = (call->func->common.fn_flags2 >> ZEND_ACC2_SUHOSIN_SELECTOR_SHIFT)
		& ZEND_SUHOSIN_MAX_CALL_SELECTOR;
	const zend_suhosin_call_context context = { sizeof(context), call, caller, phase, selector };
	const zend_object *pending = EG(exception);
	if (suhosin_calls.check && suhosin_calls.check(&context) == SUCCESS && EG(exception) == pending) {
		return true;
	}
	if (!EG(exception) || EG(exception) == pending) {
		zend_throw_error(NULL, "PHP function entry denied by the registered call policy");
	}
	return false;
}


void zend_shutdown_extensions(void)
{
	suhosin_expansion = (zend_suhosin_expansion_hooks) { 0 };
	suhosin_resources = (zend_suhosin_resource_hooks) { 0 };
	suhosin_data = (zend_suhosin_data_hooks) { 0 };
	suhosin_http = (zend_suhosin_http_hooks) { 0 };
	suhosin_code = (zend_suhosin_code_hooks) { 0 };
	suhosin_calls = (zend_suhosin_call_hooks) { 0 };
	suhosin_registration_open = false;
	zend_llist_apply(&zend_extensions, (llist_apply_func_t) zend_extension_shutdown);
	zend_llist_destroy(&zend_extensions);
}


void zend_extension_dtor(zend_extension *extension)
{
#if ZEND_EXTENSIONS_SUPPORT && !ZEND_DEBUG
	if (extension->handle && !getenv("ZEND_DONT_UNLOAD_MODULES")) {
		DL_UNLOAD(extension->handle);
	}
#endif
}


static void zend_extension_message_dispatcher(const zend_extension *extension, int num_args, va_list args)
{
	int message;
	void *arg;

	if (!extension->message_handler || num_args!=2) {
		return;
	}
	message = va_arg(args, int);
	arg = va_arg(args, void *);
	extension->message_handler(message, arg);
}


ZEND_API void zend_extension_dispatch_message(int message, void *arg)
{
	zend_llist_apply_with_arguments(&zend_extensions, (llist_apply_with_args_func_t) zend_extension_message_dispatcher, 2, message, arg);
}


ZEND_API int zend_get_resource_handle(const char *module_name)
{
	if (last_resource_number<ZEND_MAX_RESERVED_RESOURCES) {
		zend_add_system_entropy(module_name, "zend_get_resource_handle", &last_resource_number, sizeof(int));
		return last_resource_number++;
	} else {
		return -1;
	}
}

/**
 * The handle returned by this function can be used with
 * `ZEND_OP_ARRAY_EXTENSION(op_array, handle)`.
 *
 * The extension slot has been available since PHP 7.4 on user functions and
 * has been available since PHP 8.2 on internal functions.
 *
 * # Safety
 * The extension slot made available by calling this function is initialized on
 * the first call made to the function in that request. If you need to
 * initialize it before this point, call `zend_init_func_run_time_cache`.
 *
 * The function cache slots are not available if the function is a trampoline,
 * which can be checked with something like:
 *
 *     if (fbc->type == ZEND_USER_FUNCTION
 *         && !(fbc->op_array.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE)
 *     ) {
 *         // Use ZEND_OP_ARRAY_EXTENSION somehow
 *     }
 */
ZEND_API int zend_get_op_array_extension_handle(const char *module_name)
{
	int handle = zend_op_array_extension_handles++;
	zend_add_system_entropy(module_name, "zend_get_op_array_extension_handle", &zend_op_array_extension_handles, sizeof(int));
	return handle;
}

/** See zend_get_op_array_extension_handle for important usage information. */
ZEND_API int zend_get_op_array_extension_handles(const char *module_name, int handles)
{
	int handle = zend_op_array_extension_handles;
	zend_op_array_extension_handles += handles;
	zend_add_system_entropy(module_name, "zend_get_op_array_extension_handle", &zend_op_array_extension_handles, sizeof(int));
	return handle;
}

ZEND_API int zend_get_internal_function_extension_handle(const char *module_name)
{
	int handle = zend_internal_function_extension_handles++;
	zend_add_system_entropy(module_name, "zend_get_internal_function_extension_handle", &zend_internal_function_extension_handles, sizeof(int));
	return handle;
}

ZEND_API int zend_get_internal_function_extension_handles(const char *module_name, int handles)
{
	int handle = zend_internal_function_extension_handles;
	zend_internal_function_extension_handles += handles;
	zend_add_system_entropy(module_name, "zend_get_internal_function_extension_handle", &zend_internal_function_extension_handles, sizeof(int));
	return handle;
}

ZEND_API size_t zend_internal_run_time_cache_reserved_size(void) {
	return zend_internal_function_extension_handles * sizeof(void *);
}

ZEND_API void zend_init_internal_run_time_cache(void) {
	size_t rt_size = zend_internal_run_time_cache_reserved_size();
	if (rt_size) {
		size_t functions = zend_hash_num_elements(CG(function_table));
		zend_class_entry *ce;
		ZEND_HASH_MAP_FOREACH_PTR(CG(class_table), ce) {
			functions += zend_hash_num_elements(&ce->function_table);
		} ZEND_HASH_FOREACH_END();

		size_t alloc_size = functions * rt_size;
		char *ptr = pemalloc(alloc_size, 1);

		CG(internal_run_time_cache) = ptr;
		CG(internal_run_time_cache_size) = alloc_size;

		zend_internal_function *zif;
		ZEND_HASH_MAP_FOREACH_PTR(CG(function_table), zif) {
			if (!ZEND_USER_CODE(zif->type) && ZEND_MAP_PTR_GET(zif->run_time_cache) == NULL) {
				ZEND_MAP_PTR_SET(zif->run_time_cache, (void *)ptr);
				ptr += rt_size;
			}
		} ZEND_HASH_FOREACH_END();
		ZEND_HASH_MAP_FOREACH_PTR(CG(class_table), ce) {
			ZEND_HASH_MAP_FOREACH_PTR(&ce->function_table, zif) {
				if (!ZEND_USER_CODE(zif->type) && ZEND_MAP_PTR_GET(zif->run_time_cache) == NULL) {
					ZEND_MAP_PTR_SET(zif->run_time_cache, (void *)ptr);
					ptr += rt_size;
				}
			} ZEND_HASH_FOREACH_END();
		} ZEND_HASH_FOREACH_END();
	}
}

ZEND_API void zend_reset_internal_run_time_cache(void) {
	if (CG(internal_run_time_cache)) {
		memset(CG(internal_run_time_cache), 0, CG(internal_run_time_cache_size));
	}
}

ZEND_API zend_extension *zend_get_extension(const char *extension_name)
{
	zend_llist_element *element;

	for (element = zend_extensions.head; element; element = element->next) {
		zend_extension *extension = (zend_extension *) element->data;

		if (!strcmp(extension->name, extension_name)) {
			return extension;
		}
	}
	return NULL;
}

typedef struct _zend_extension_persist_data {
	zend_op_array *op_array;
	size_t         size;
	char          *mem;
} zend_extension_persist_data;

static void zend_extension_op_array_persist_calc_handler(zend_extension *extension, zend_extension_persist_data *data)
{
	if (extension->op_array_persist_calc) {
		data->size += extension->op_array_persist_calc(data->op_array);
	}
}

static void zend_extension_op_array_persist_handler(zend_extension *extension, zend_extension_persist_data *data)
{
	if (extension->op_array_persist) {
		size_t size = extension->op_array_persist(data->op_array, data->mem);
		if (size) {
			data->mem = (void*)((char*)data->mem + size);
			data->size += size;
		}
	}
}

ZEND_API size_t zend_extensions_op_array_persist_calc(zend_op_array *op_array)
{
	if (zend_extension_flags & ZEND_EXTENSIONS_HAVE_OP_ARRAY_PERSIST_CALC) {
		zend_extension_persist_data data;

		data.op_array = op_array;
		data.size = 0;
		data.mem  = NULL;
		zend_llist_apply_with_argument(&zend_extensions, (llist_apply_with_arg_func_t) zend_extension_op_array_persist_calc_handler, &data);
		return data.size;
	}
	return 0;
}

ZEND_API size_t zend_extensions_op_array_persist(zend_op_array *op_array, void *mem)
{
	if (zend_extension_flags & ZEND_EXTENSIONS_HAVE_OP_ARRAY_PERSIST) {
		zend_extension_persist_data data;

		data.op_array = op_array;
		data.size = 0;
		data.mem  = mem;
		zend_llist_apply_with_argument(&zend_extensions, (llist_apply_with_arg_func_t) zend_extension_op_array_persist_handler, &data);
		return data.size;
	}
	return 0;
}
