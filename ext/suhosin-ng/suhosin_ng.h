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

#ifndef SUHOSIN_NG_H
#define SUHOSIN_NG_H

#include "php.h"
#include "zend/call_abi.h"

#define SUHOSIN_NG_NAME "suhosin-ng"
#define SUHOSIN_NG_VERSION "0.10.0-dev"
#define SUHOSIN_NG_RULE_DYNAMIC_STRINGS "code.dynamic_strings"
#define SUHOSIN_NG_REASON_DYNAMIC_STRINGS "dynamic_string_denied"

typedef struct {
	zend_string *name;
	zend_string *value;
} suhosin_ng_env;

typedef struct {
	zend_string *cwd;
	zend_string **argv;
	uint32_t argc;
	suhosin_ng_env *env;
	uint32_t env_count;
} suhosin_ng_process_rule;

typedef struct {
	zend_string *scope;
	zend_string *name;
	zend_string *prefix;
	uint32_t argument;
} suhosin_ng_function_rule;

typedef enum {
	SUHOSIN_NG_INI_URL_INCLUDE,
	SUHOSIN_NG_INI_SESSION_COOKIES_ONLY,
	SUHOSIN_NG_INI_SESSION_HANDLER,
	SUHOSIN_NG_INI_SESSION_SERIALIZER,
	SUHOSIN_NG_INI_SESSION_STRICT,
	SUHOSIN_NG_INI_SESSION_SECURE,
	SUHOSIN_NG_INI_SESSION_HTTPONLY,
	SUHOSIN_NG_INI_SESSION_SAMESITE,
	SUHOSIN_NG_INI_SESSION_UPLOAD_PROGRESS,
	SUHOSIN_NG_INI_MEMORY_LIMIT,
	SUHOSIN_NG_INI_MAX_MEMORY_LIMIT,
	SUHOSIN_NG_INI_MEMORY_HARD_LIMIT_PERCENT,
	SUHOSIN_NG_INI_MAX_EXECUTION_TIME,
	SUHOSIN_NG_INI_COUNT
} suhosin_ng_ini_key;

#define SUHOSIN_NG_RESOURCE_FIRST SUHOSIN_NG_INI_MEMORY_LIMIT

typedef struct {
	zend_long value;
	bool set;
} suhosin_ng_fixed_resource;

typedef enum {
	SUHOSIN_NG_UNSET,
	SUHOSIN_NG_ALLOW,
	SUHOSIN_NG_DENY
} suhosin_ng_action;

typedef struct {
	zend_string **values;
	uint32_t count;
} suhosin_ng_names;

typedef struct {
	suhosin_ng_names handlers;
	suhosin_ng_names serializers;
	zend_string *same_site;
} suhosin_ng_session_policy;

typedef struct {
	bool deny_dynamic_strings;
	bool observe;
	bool engine;
	suhosin_ng_function_rule *functions;
	uint32_t function_count;
	zend_long max_call_depth;
	zend_string **code_roots;
	uint32_t code_root_count;
	bool restrict_process;
	suhosin_ng_process_rule *process_allow;
	uint32_t process_count;
	suhosin_ng_action dl;
	suhosin_ng_action ffi;
	suhosin_ng_action wrappers;
	suhosin_ng_action unserialize;
	zend_long unserialize_bytes;
	zend_long unserialize_depth;
	bool unserialize_no_classes;
	suhosin_ng_action ini[SUHOSIN_NG_INI_COUNT];
	suhosin_ng_fixed_resource resource[SUHOSIN_NG_INI_COUNT - SUHOSIN_NG_RESOURCE_FIRST];
	suhosin_ng_session_policy session;
	zend_suhosin_http_limits http;
	zend_suhosin_data_limits data;
	suhosin_ng_action resources[ZEND_SUHOSIN_RESOURCE_COUNT];
	uint64_t expansion[ZEND_SUHOSIN_EXPANSION_SOURCE_COUNT];
	uint64_t expansion_request;
	bool runtime_policy;
	bool expansion_policy;
	zend_long max_events;
	char fingerprint[65];
} suhosin_ng_policy;

typedef struct {
	uint64_t fields[ZEND_SUHOSIN_HTTP_SOURCE_COUNT];
	uint64_t decoded[ZEND_SUHOSIN_HTTP_SOURCE_COUNT];
	uint64_t files;
	uint64_t file_bytes;
	uint64_t total_file_bytes;
	zend_suhosin_http_context denial;
	bool multipart;
	bool multipart_delegated;
} suhosin_ng_form_attempt;

typedef struct {
	zend_long events;
	char id[33];
	bool active;
	bool early_fpm;
	bool initialized;
	bool explicit_form_active;
	suhosin_ng_form_attempt initial_form, explicit_form;
	uint64_t expansion_bytes;
} suhosin_ng_request;

const char *suhosin_ng_policy_load(suhosin_ng_policy *policy, const char *path);
void suhosin_ng_policy_free(suhosin_ng_policy *policy);
const suhosin_ng_policy *suhosin_ng_active_policy(void);
suhosin_ng_request *suhosin_ng_active_request(void);
bool suhosin_ng_check_http_measured(const zend_suhosin_http_context *context,
	const zend_suhosin_measurement *measurement);
void suhosin_ng_throw_http(const zend_suhosin_http_context *context);
const char *suhosin_ng_http_install(const suhosin_ng_policy *policy);
void suhosin_ng_http_verify(void);
void suhosin_ng_http_restore(void);
void suhosin_ng_http_info(void);
bool suhosin_ng_initial_input_denied(void);
void suhosin_ng_http_request_headers(void);
const char *suhosin_ng_engine_attach(const suhosin_ng_policy *policy);
void suhosin_ng_engine_info(void);
const char *suhosin_ng_ini_name(suhosin_ng_ini_key key);
bool suhosin_ng_parse_resource(suhosin_ng_ini_key key, const zend_string *text, zend_long *value);
bool suhosin_ng_name_allowed(const suhosin_ng_names *names, const char *name, size_t length);
bool suhosin_ng_is_pipe_spec(const HashTable *descriptors);
bool suhosin_ng_violation(const char *operation, const char *rule, const char *reason);
bool suhosin_ng_violation_measured(const char *operation, const char *rule, const char *reason,
	const zend_suhosin_measurement *measurement);
void suhosin_ng_throw_violation(const char *operation, const char *rule, const char *reason);
bool suhosin_ng_violation_status(const char *operation, const char *rule, const char *reason, bool runtime);
bool suhosin_ng_violation_status_measured(const char *operation, const char *rule, const char *reason,
	bool runtime, const zend_suhosin_measurement *measurement);
const char *suhosin_ng_adapters_install(const suhosin_ng_policy *policy);
const char *suhosin_ng_adapters_post_startup(const suhosin_ng_policy *policy);
void suhosin_ng_adapters_verify(void);
void suhosin_ng_adapters_restore(void);
void suhosin_ng_adapters_info(void);
const char *suhosin_ng_code_install(const suhosin_ng_policy *policy);
void suhosin_ng_code_before_startup(void);
void suhosin_ng_code_after_startup(bool expect_opcache);
void suhosin_ng_code_verify(void);
void suhosin_ng_code_activate(void);
void suhosin_ng_code_restore(void);
void suhosin_ng_opcache_info(void);
void suhosin_ng_opcache_check(bool require_jit, bool expect_opcache, bool preload);
const char *suhosin_ng_code_root_check(const zend_string *root, bool startup);
int suhosin_ng_events_open(void);
void suhosin_ng_event(int fd, const suhosin_ng_policy *policy, suhosin_ng_request *request,
	const char *operation, const char *rule, const char *reason, const zend_suhosin_measurement *measurement);
unsigned long suhosin_ng_events_lost(void);

#endif
