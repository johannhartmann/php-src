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

static const zend_suhosin_code_api *api;
static const unsigned char fingerprint[ZEND_SUHOSIN_FINGERPRINT_SIZE] = { 0x32 };
static bool late;
static bool deny_string_request;

static bool fixture_basename(const zend_string *name, const char *literal)
{
	if (!name) {
		return false;
	}
	const char *base = strrchr(ZSTR_VAL(name), '/');
	return strcmp(base ? base + 1 : ZSTR_VAL(name), literal) == 0;
}

static zend_result fixture_deny(const char *message)
{
	zend_throw_exception(zend_ce_exception, message, 0);
	return FAILURE;
}

static zend_result fixture_code(const zend_suhosin_code_context *context)
{
	if (context->size != sizeof(*context)) {
		zend_error_noreturn(E_ERROR, "P2 test context mismatch");
	}
	switch (context->phase) {
		case ZEND_SUHOSIN_FILE_REQUEST:
			if (context->filename && zend_string_starts_with_literal(context->filename, "p2fixture://")) {
				return fixture_deny("file request denied");
			}
			if (fixture_basename(context->filename, "empty.php")
					&& !(context->flags & ZEND_SUHOSIN_CODE_PRELOAD)) {
				return fixture_deny("empty include request denied");
			}
			break;
		case ZEND_SUHOSIN_FILE_OPENED:
			if (!context->file || context->file->type == ZEND_HANDLE_FILENAME) {
				zend_error_noreturn(E_ERROR, "P2 test expected opened handle");
			}
			if (fixture_basename(context->filename, "cold.php")) {
				return fixture_deny("opened object denied");
			}
			break;
		case ZEND_SUHOSIN_FILE_CACHED:
			if (fixture_basename(context->filename, "warm.php")) {
				return fixture_deny(context->flags & ZEND_SUHOSIN_CODE_PRECOMPILE
					? "cached precompile denied" : "cached object denied");
			}
			break;
		case ZEND_SUHOSIN_STRING_REQUEST:
			if (deny_string_request) {
				return fixture_deny("string request denied");
			}
			break;
		case ZEND_SUHOSIN_STRING_COMPILE:
			return fixture_deny("string compile denied");
		default:
			zend_error_noreturn(E_ERROR, "P2 test unexpected phase");
	}
	return SUCCESS;
}

static const zend_suhosin_code_hooks hooks = { sizeof(hooks), fixture_code };

static int fixture_startup(zend_extension *extension)
{
	const zend_suhosin_api *base = zend_suhosin_get_api(ZEND_SUHOSIN_CODE_API_VERSION);
	if (!base || base->version != ZEND_SUHOSIN_CODE_API_VERSION
			|| base->size != sizeof(*api) || !(base->capabilities & ZEND_SUHOSIN_CAP_CODE_ADMISSION)) {
		zend_error_noreturn(E_CORE_ERROR, "P2 test API mismatch");
	}
	api = (const zend_suhosin_code_api *) base;
	zend_suhosin_code_hooks incompatible = { 0, fixture_code };
	if (api->register_code(NULL, fingerprint) != FAILURE
			|| api->register_code(&incompatible, fingerprint) != FAILURE) {
		zend_error_noreturn(E_CORE_ERROR, "P2 test accepted invalid code policy");
	}
	late = getenv("SUHOSIN_P2_LATE") != NULL;
	deny_string_request = getenv("SUHOSIN_P2_STRING_REQUEST") != NULL;
	if (!late && (api->register_code(&hooks, fingerprint) != SUCCESS
			|| api->register_code(&hooks, fingerprint) != FAILURE)) {
		zend_error_noreturn(E_CORE_ERROR, "P2 test registration mismatch");
	}
	return SUCCESS;
}

static void fixture_activate(void)
{
	if (late && api->register_code(&hooks, fingerprint) != FAILURE) {
		zend_error_noreturn(E_CORE_ERROR, "P2 test allowed registration after startup");
	}
}

ZEND_EXTENSION();

ZEND_EXT_API zend_extension zend_extension_entry = {
	.name = "suhosin-ng P2 test consumer",
	.version = "1",
	.author = "suhosin-ng contributors",
	.URL = "",
	.copyright = "PHP Group and Contributors",
	.startup = fixture_startup,
	.activate = fixture_activate,
	.resource_number = -1,
};
