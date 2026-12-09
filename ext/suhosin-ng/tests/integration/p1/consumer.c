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

#include "php.h"
#include "Zend/zend_extensions.h"
#include "Zend/zend_exceptions.h"
#include "Zend/zend_suhosin.h"

#define ZEND_EXT_API __attribute__((visibility("default")))

static bool late;
static const zend_suhosin_api *api;
static const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE] = { 0x31 };

static bool fixture_name(const zend_string *name, const char *literal)
{
	return name && zend_string_equals_cstr(name, literal, strlen(literal));
}

static uint32_t fixture_select(const zend_function *function)
{
	const zend_string *name = function->common.function_name;
	const zend_class_entry *scope = function->common.scope;

	if (scope) {
		return fixture_name(scope->name, "P1FixtureBase")
			&& (fixture_name(name, "checked") || fixture_name(name, "__call"));
	}
	return fixture_name(name, "p1_entry") || fixture_name(name, "p1_hot") || fixture_name(name, "p1_generator")
		|| fixture_name(name, "strlen") || fixture_name(name, "strtolower")
		|| fixture_name(name, "array_key_exists") || fixture_name(name, "array_slice")
		|| fixture_name(name, "define");
}

static zend_result fixture_check(const zend_suhosin_call_context *context)
{
	const zend_string *name = context->call->func->common.function_name;
	const zval *first = NULL;
	const zend_string *argument;
	const char *message = "P1 denied";

	if (context->size != sizeof(*context) || context->selector != 1) {
		return FAILURE;
	}
	if (ZEND_CALL_NUM_ARGS(context->call)) {
		first = ZEND_CALL_ARG(context->call, 1);
		ZVAL_DEREF(first);
	}
	argument = first && Z_TYPE_P(first) == IS_STRING ? Z_STR_P(first) : NULL;
	switch (context->phase) {
		case ZEND_SUHOSIN_GENERATOR_START:
			if (!fixture_name(argument, "deny-start")) {
				return SUCCESS;
			}
			message = "P1 generator start denied";
			break;
		case ZEND_SUHOSIN_GENERATOR_RESUME:
			if (!fixture_name(argument, "deny-resume")) {
				return SUCCESS;
			}
			message = "P1 generator resume denied";
			break;
		case ZEND_SUHOSIN_GENERATOR_CLOSE:
			if (!fixture_name(argument, "deny-close")) {
				return SUCCESS;
			}
			message = "P1 generator close denied";
			break;
		case ZEND_SUHOSIN_CALL_ENTER:
			if (!fixture_name(argument, "blocked") && !fixture_name(argument, "P1_BLOCKED_CONSTANT")
					&& !fixture_name(name, "array_slice")) {
				return SUCCESS;
			}
			break;
	}
	zend_throw_exception(zend_ce_exception, message, 0);
	return FAILURE;
}

static const zend_suhosin_call_hooks hooks = {
	sizeof(zend_suhosin_call_hooks), fixture_select, fixture_check,
};

static int fixture_startup(zend_extension *extension)
{
	api = zend_suhosin_get_api(ZEND_SUHOSIN_API_VERSION);
	if (!api || api->size != sizeof(*api) || !(api->capabilities & ZEND_SUHOSIN_CAP_INTERPRETER_CALLS)
			|| zend_suhosin_get_api(UINT32_MAX)
			|| api->register_calls(NULL, fingerprint) != FAILURE) {
		zend_error_noreturn(E_CORE_ERROR, "P1 test API mismatch");
	}
	late = getenv("SUHOSIN_P1_LATE") != NULL;
	if (!late && (api->register_calls(&hooks, fingerprint) != SUCCESS
			|| api->register_calls(&hooks, fingerprint) != FAILURE)) {
		zend_error_noreturn(E_CORE_ERROR, "P1 test registration mismatch");
	}
	return SUCCESS;
}

static void fixture_activate(void)
{
	if (late && api->register_calls(&hooks, fingerprint) != FAILURE) {
		zend_error_noreturn(E_CORE_ERROR, "P1 test allowed registration after startup");
	}
}

ZEND_EXTENSION();

ZEND_EXT_API zend_extension zend_extension_entry = {
	.name = "suhosin-ng P1 test consumer",
	.version = "1",
	.author = "suhosin-ng contributors",
	.URL = "",
	.copyright = "PHP Group and Contributors",
	.startup = fixture_startup,
	.activate = fixture_activate,
	.resource_number = -1,
};
