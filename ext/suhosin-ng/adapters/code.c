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
#include "../zend/call_abi.h"
#include "Zend/zend_extensions.h"
#include "ext/standard/info.h"
#include "main/SAPI.h"
#include "main/fopen_wrappers.h"

#include <ctype.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define SUHOSIN_NG_CODE_ROOT_RULE "code.local_roots"
#define SUHOSIN_NG_NON_FILE_RULE "code.non_file_sources"
#define SUHOSIN_NG_MAX_SYMLINKS 40

typedef struct {
	zend_op_array *(*compile)(zend_file_handle *, int);
	zend_result (*open)(zend_file_handle *);
	zend_string *(*resolve)(zend_string *);
} suhosin_ng_code_hooks;

typedef struct {
	const char *reason;
	const char *rule;
	struct stat identity;
	bool unresolved;
} suhosin_ng_source;

static suhosin_ng_code_hooks original_hooks, runtime_hooks;
static zif_handler original_precompile;
static bool policy_hooks_ready;
static bool runtime_hooks_ready;
static bool opcache_active;
static bool preload_active;
static bool phar_compiler;
static void (*opcache_jit_status)(zval *);
static bool defer_root_permissions;
static _Atomic uint64_t checked_worker;

static bool suhosin_ng_readonly(const char *path)
{
	struct statvfs fs;
	return statvfs(path, &fs) == 0 && (fs.f_flag & ST_RDONLY);
}

static bool suhosin_ng_mutable(const char *path, const struct stat *sb, uid_t uid)
{
	/* Ownership grants chmod even for a currently read-only inode. */
	if (sb->st_uid != uid && uid != 0 && faccessat(AT_FDCWD, path, W_OK, AT_EACCESS) != 0
			&& (errno == EACCES || errno == EROFS)) {
		return false;
	}
	return !suhosin_ng_readonly(path);
}

static bool suhosin_ng_absolute(const char *path, char result[MAXPATHLEN])
{
	if (path[0] == '/') {
		size_t len = strlen(path);
		if (len >= MAXPATHLEN) {
			return false;
		}
		memcpy(result, path, len + 1);
		return true;
	}
	if (!VCWD_GETCWD(result, MAXPATHLEN)) {
		return false;
	}
	size_t cwd_len = strlen(result);
	size_t path_len = strlen(path);
	if (cwd_len + 1 + path_len >= MAXPATHLEN) {
		return false;
	}
	result[cwd_len++] = '/';
	memcpy(result + cwd_len, path, path_len + 1);
	return true;
}

/* Walk the spelling actually selected by PHP, including symlink targets.
 * The deployment must prevent administrative replacement during the lifetime
 * of the process; this does not make a check and a later independent open atomic. */
static const char *suhosin_ng_walk(const char *path, char resolved[MAXPATHLEN],
	struct stat *object, bool directory, bool check_mutability)
{
	char remaining[MAXPATHLEN], target[MAXPATHLEN];
	size_t resolved_len = 1;
	unsigned symlinks = 0;
	uid_t uid = geteuid();
	struct stat parent;

	if (!suhosin_ng_absolute(path, remaining) || lstat("/", &parent) != 0) {
		return "context_unavailable";
	}
	memcpy(resolved, "/", 2);
	const char *next = remaining;
	bool parent_mutable = check_mutability && suhosin_ng_mutable(resolved, &parent, uid);
	for (;;) {
		while (*next == '/') {
			next++;
		}
		if (!*next) {
			*object = parent;
			break;
		}
		const char *end = strchr(next, '/');
		if (!end) {
			end = next + strlen(next);
		}
		size_t length = end - next;
		if (length == 1 && next[0] == '.') {
			next = end;
			continue;
		}
		if (length == 2 && next[0] == '.' && next[1] == '.') {
			while (resolved_len > 1 && resolved[--resolved_len] != '/') {
			}
			resolved[resolved_len] = '\0';
			if (resolved_len == 1) {
				resolved[0] = '/';
			}
			if (lstat(resolved, &parent) != 0 || !S_ISDIR(parent.st_mode)) {
				return "context_unavailable";
			}
			parent_mutable = check_mutability && suhosin_ng_mutable(resolved, &parent, uid);
			next = end;
			continue;
		}
		size_t append = resolved_len == 1 ? 1 : resolved_len + 1;
		if (!S_ISDIR(parent.st_mode) || append + length >= MAXPATHLEN) {
			return "context_unavailable";
		}
		resolved[append - 1] = '/';
		memcpy(resolved + append, next, length);
		resolved[append + length] = '\0';
		struct stat candidate;
		if (lstat(resolved, &candidate) != 0) {
			return "context_unavailable";
		}
		if (parent_mutable && (!(parent.st_mode & S_ISVTX) || uid == 0
				|| parent.st_uid == uid || candidate.st_uid == uid)) {
			return "mutable_code_path";
		}
		if (S_ISLNK(candidate.st_mode)) {
			if (++symlinks > SUHOSIN_NG_MAX_SYMLINKS) {
				return "context_unavailable";
			}
			ssize_t used = readlink(resolved, target, sizeof(target));
			if (used <= 0 || (size_t) used + strlen(end) >= sizeof(target)) {
				return "context_unavailable";
			}
			memcpy(target + used, end, strlen(end) + 1);
			memcpy(remaining, target, used + strlen(end) + 1);
			if (target[0] == '/') {
				memcpy(resolved, "/", 2);
				resolved_len = 1;
				if (lstat("/", &parent) != 0) {
					return "context_unavailable";
				}
				parent_mutable = check_mutability && suhosin_ng_mutable(resolved, &parent, uid);
			} else {
				resolved[resolved_len] = '\0';
			}
			next = remaining;
			continue;
		}
		resolved_len = append + length;
		parent = candidate;
		parent_mutable = check_mutability && suhosin_ng_mutable(resolved, &parent, uid);
		next = end;
	}
	if (directory ? !S_ISDIR(object->st_mode) : !S_ISREG(object->st_mode)) {
		return "non_regular_code_path";
	}
	return parent_mutable ? "mutable_code_path" : NULL;
}

const char *suhosin_ng_code_root_check(const zend_string *root, bool startup)
{
	char resolved[MAXPATHLEN];
	struct stat identity;
	const char *path = ZSTR_VAL(root);
	/* A root FPM master validates the spelling here and workers verify
	 * permissions under their effective identity before running PHP. */
	bool verify_permissions = !startup || geteuid() != 0 || strcmp(sapi_module.name, "fpm-fcgi");

	if (!ZSTR_LEN(root) || path[0] != '/' || zend_str_has_nul_byte(root)) {
		return "code.local_roots must contain canonical absolute directories";
	}
	const char *reason = suhosin_ng_walk(path, resolved, &identity, true, verify_permissions);
	if (reason) {
		return !strcmp(reason, "mutable_code_path") ? "code.local_roots must be immutable for the PHP identity"
			: "code.local_roots must contain accessible directories";
	}
	return strcmp(path, resolved) ? "code.local_roots must contain canonical absolute directories" : NULL;
}

static size_t suhosin_ng_scheme(const char *path)
{
	const char *p = path;
	while (isalnum((unsigned char) *p) || *p == '+' || *p == '-' || *p == '.') {
		p++;
	}
	size_t length = p - path;
	return *p == ':' && length > 1 && (!strncmp(p + 1, "//", 2)
		|| (length == 4 && !strncasecmp(path, "data", 4))) ? length : 0;
}

/* This is a name check, not a call into a wrapper. Check the exact-case
 * mapping as well as the built-in lowercase fallback before PHP resolves it. */
static const char *suhosin_ng_local_path(const char *path)
{
	size_t scheme = suhosin_ng_scheme(path);
	const HashTable *wrappers = php_stream_get_url_stream_wrappers_hash();
	if (zend_hash_str_find_ptr(wrappers, ZEND_STRL("file")) != &php_plain_files_wrapper) {
		return NULL;
	}
	if (!scheme) {
		return path;
	}
	if (scheme != 4 || strncasecmp(path, "file://", 7)) {
		return NULL;
	}
	const void *exact = zend_hash_str_find_ptr(wrappers, path, scheme);
	if (exact && exact != &php_plain_files_wrapper) {
		return NULL;
	}
	path += 7;
	if (!strncasecmp(path, "localhost/", 10)) {
		path += 9;
	}
	return path[0] == '/' ? path : NULL;
}

static bool suhosin_ng_direct_path(const char *filename, const char *include_path)
{
	return filename[0] == '/' || suhosin_ng_scheme(filename)
		|| !strncmp(filename, "./", 2) || !strncmp(filename, "../", 3)
		|| !include_path || !*include_path;
}

static const char *suhosin_ng_path_end(const char *entry)
{
	size_t scheme = suhosin_ng_scheme(entry);
	const char *end = strchr(entry + (scheme ? scheme + 1 : 0), DEFAULT_DIR_SEPARATOR);
	return end ? end : entry + strlen(entry);
}

static bool suhosin_ng_local_resolution(const char *filename, const char *include_path)
{
	if (!suhosin_ng_local_path(filename)) {
		return false;
	}
	if (suhosin_ng_direct_path(filename, include_path)) {
		return true;
	}
	const char *entry = include_path;
	while (*entry) {
		if (!suhosin_ng_local_path(entry)) {
			return false;
		}
		const char *end = suhosin_ng_path_end(entry);
		entry = *end ? end + 1 : end;
	}
	if (zend_is_executing()) {
		zend_string *caller = zend_get_executed_filename_ex();
		if (caller && !suhosin_ng_local_path(ZSTR_VAL(caller))) {
			return false;
		}
	}
	return true;
}

static bool suhosin_ng_in_roots(const char *path)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	size_t path_len = strlen(path);
	for (uint32_t i = 0; i < policy->code_root_count; i++) {
		const zend_string *root = policy->code_roots[i];
		size_t root_len = ZSTR_LEN(root);
		if (path_len > root_len && !memcmp(ZSTR_VAL(root), path, root_len)
				&& (root_len == 1 || path[root_len] == '/')) {
			return true;
		}
	}
	return false;
}

static bool suhosin_ng_candidate(const char *candidate, const char *expected, struct stat *identity,
	const char **reason)
{
	char native[MAXPATHLEN], checked[MAXPATHLEN];
	const char *local = suhosin_ng_local_path(candidate);
	if (!local || !VCWD_REALPATH(local, native) || strcmp(native, expected)) {
		return false;
	}
	*reason = suhosin_ng_walk(local, checked, identity, false, true);
	if (!*reason && strcmp(checked, expected)) {
		*reason = "context_unavailable";
	}
	return true;
}

/* Obtain the spelling that produced PHP's canonical result. Never accept a
 * recovered candidate that does not agree with the native resolver. */
static const char *suhosin_ng_selected_path(const char *path, const char *expected,
	const char *include_path, struct stat *identity)
{
	const char *reason;
	if (suhosin_ng_direct_path(path, include_path)) {
		return suhosin_ng_candidate(path, expected, identity, &reason) ? reason : "context_unavailable";
	}
	char candidate[MAXPATHLEN];
	size_t filename_len = strlen(path);
	const char *entry = include_path;
	while (*entry) {
		const char *end = suhosin_ng_path_end(entry);
		size_t len = end - entry;
		if (len + 1 + filename_len < sizeof(candidate)) {
			memcpy(candidate, entry, len);
			candidate[len] = '/';
			memcpy(candidate + len + 1, path, filename_len + 1);
			if (suhosin_ng_candidate(candidate, expected, identity, &reason)) {
				return reason;
			}
		}
		entry = *end ? end + 1 : end;
	}
	if (zend_is_executing()) {
		zend_string *caller = zend_get_executed_filename_ex();
		const char *last_slash = caller ? strrchr(ZSTR_VAL(caller), '/') : NULL;
		if (last_slash) {
			size_t len = last_slash - ZSTR_VAL(caller) + 1;
			if (len + filename_len < sizeof(candidate)) {
				memcpy(candidate, ZSTR_VAL(caller), len);
				memcpy(candidate + len, path, filename_len + 1);
				return suhosin_ng_candidate(candidate, expected, identity, &reason) ? reason : "context_unavailable";
			}
		}
	}
	return "context_unavailable";
}

static bool suhosin_ng_archive_name(const char *name)
{
	if (!phar_compiler) {
		return false;
	}
	const char *base = strrchr(name, '/');
	const char *marker = base ? base + 1 : name;
	while ((marker = strstr(marker, ".phar"))) {
		marker += strlen(".phar");
		if (!*marker || *marker == '.') {
			return true;
		}
	}
	return false;
}

static suhosin_ng_source suhosin_ng_check_source(const zend_string *path, bool opened)
{
	suhosin_ng_source result = { .rule = SUHOSIN_NG_CODE_ROOT_RULE };
	const char *include_path = opened ? NULL : PG(include_path);
	const char *filename = path ? ZSTR_VAL(path) : NULL;

	if (!path || !ZSTR_LEN(path) || zend_str_has_nul_byte(path)) {
		result.reason = "context_unavailable";
		return result;
	}
	if (zend_string_equals_literal(path, "Standard input code") || suhosin_ng_archive_name(filename)
			|| !suhosin_ng_local_resolution(filename, include_path)) {
		result.rule = SUHOSIN_NG_NON_FILE_RULE;
		result.reason = "non_file_code_source";
		return result;
	}
	zend_string *resolved = php_resolve_path(filename, ZSTR_LEN(path), include_path);
	if (!resolved) {
		result.unresolved = true;
		result.reason = "context_unavailable";
	} else if (suhosin_ng_archive_name(ZSTR_VAL(resolved))) {
		result.rule = SUHOSIN_NG_NON_FILE_RULE;
		result.reason = "non_file_code_source";
	} else if (!suhosin_ng_in_roots(ZSTR_VAL(resolved))) {
		result.reason = "code_outside_roots";
	} else {
		result.reason = suhosin_ng_selected_path(filename, ZSTR_VAL(resolved), include_path, &result.identity);
	}
	if (resolved) {
		zend_string_release(resolved);
	}
	return result;
}

static bool suhosin_ng_reject_source(const suhosin_ng_source *source, const char *operation)
{
	return source->reason && suhosin_ng_violation(operation, source->rule, source->reason);
}

static bool suhosin_ng_identical_file(const struct stat *expected, const struct stat *actual)
{
	return S_ISREG(actual->st_mode) && actual->st_dev == expected->st_dev && actual->st_ino == expected->st_ino;
}

static bool suhosin_ng_opened_identity(const zend_file_handle *handle, const struct stat *identity)
{
	if (handle->type == ZEND_HANDLE_FP) {
		struct stat opened;
		return handle->handle.fp && fstat(fileno(handle->handle.fp), &opened) == 0
			&& suhosin_ng_identical_file(identity, &opened);
	}
	if (handle->type == ZEND_HANDLE_STREAM) {
		if (handle->handle.stream.reader != (zend_stream_reader_t) php_stream_read) {
			return false;
		}
		php_stream *stream = handle->handle.stream.handle;
		php_stream_statbuf opened;
		return stream && stream->wrapper == &php_plain_files_wrapper && !stream->readfilters.head
			&& php_stream_stat(stream, &opened) == 0
			&& suhosin_ng_identical_file(identity, &opened.sb);
	}
	/* OPcache may return a canonical filename in lieu of opening a stream. */
	return handle->type == ZEND_HANDLE_FILENAME;
}

static suhosin_ng_source suhosin_ng_check_handle(const zend_file_handle *handle)
{
	bool stdio = handle->type == ZEND_HANDLE_FP;
	if (stdio && handle->handle.fp == stdin) {
		return (suhosin_ng_source) { .rule = SUHOSIN_NG_NON_FILE_RULE, .reason = "non_file_code_source" };
	}
	if (handle->filename && suhosin_ng_archive_name(ZSTR_VAL(handle->filename))) {
		return (suhosin_ng_source) { .rule = SUHOSIN_NG_NON_FILE_RULE, .reason = "non_file_code_source" };
	}
	zend_string *path = !stdio && handle->opened_path ? handle->opened_path : handle->filename;
	suhosin_ng_source source = suhosin_ng_check_source(path, stdio || handle->opened_path || handle->primary_script);
	if (!source.reason && !suhosin_ng_opened_identity(handle, &source.identity)) {
		source.reason = "opened_code_identity_changed";
	}
	return source;
}

zend_result suhosin_ng_check_code(const zend_suhosin_code_context *context)
{
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	if (context->size != sizeof(*context)) {
		zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P2 code context");
	}
	switch (context->phase) {
		case ZEND_SUHOSIN_STRING_REQUEST:
			return policy->deny_dynamic_strings && suhosin_ng_violation("compile_string",
				SUHOSIN_NG_RULE_DYNAMIC_STRINGS, SUHOSIN_NG_REASON_DYNAMIC_STRINGS) ? FAILURE : SUCCESS;
		case ZEND_SUHOSIN_STRING_COMPILE:
			/* The string has no file identity. Its own source rule applied at request. */
			return SUCCESS;
		case ZEND_SUHOSIN_FILE_REQUEST: {
			if (!policy->code_root_count) {
				return SUCCESS;
			}
			const zend_file_handle *file = context->file;
			suhosin_ng_source source = file && file->type != ZEND_HANDLE_FILENAME
				? suhosin_ng_check_handle(file)
				: suhosin_ng_check_source(context->filename, context->flags & ZEND_SUHOSIN_CODE_PRIMARY);
			/* A plain filename that does not resolve has no object to admit yet.
			 * Keep PHP's ordinary missing-file behavior, including SPL's search. */
			if (source.unresolved && (!file || file->type == ZEND_HANDLE_FILENAME)) {
				return SUCCESS;
			}
			const char *operation = context->flags & ZEND_SUHOSIN_CODE_PRECOMPILE ? "opcache_compile_file" : "request_code";
			if (context->flags & ZEND_SUHOSIN_CODE_SAPI_OPEN) {
				/* The SAPI still owns its response and has no PHP frame to unwind. */
				return source.reason && suhosin_ng_violation_status(operation, source.rule,
					source.reason, false) ? FAILURE : SUCCESS;
			}
			return suhosin_ng_reject_source(&source, operation) ? FAILURE : SUCCESS;
		}
		case ZEND_SUHOSIN_FILE_OPENED: {
			if (!context->file || context->file->type == ZEND_HANDLE_FILENAME) {
				zend_error_noreturn(E_ERROR, "suhosin-ng: P2 did not supply an opened code object");
			}
			if (!policy->code_root_count) {
				return SUCCESS;
			}
			suhosin_ng_source source = suhosin_ng_check_handle(context->file);
			return suhosin_ng_reject_source(&source, "opened_code_object") ? FAILURE : SUCCESS;
		}
		case ZEND_SUHOSIN_FILE_CACHED: {
			if (!policy->code_root_count) {
				return SUCCESS;
			}
			suhosin_ng_source source = suhosin_ng_check_source(context->filename, true);
			return suhosin_ng_reject_source(&source, "cached_code_object") ? FAILURE : SUCCESS;
		}
		default:
			zend_error_noreturn(E_ERROR, "suhosin-ng: invalid P2 code phase");
	}
}

static zend_string *suhosin_ng_resolve(zend_string *filename, const suhosin_ng_code_hooks *next)
{
	if (!suhosin_ng_active_policy()->code_root_count) {
		return next->resolve(filename);
	}
	suhosin_ng_source source = suhosin_ng_check_source(filename, false);
	if (suhosin_ng_reject_source(&source, "resolve_code")) {
		return NULL;
	}
	zend_string *resolved = next->resolve(filename);
	if (resolved && !source.reason) {
		source = suhosin_ng_check_source(resolved, true);
		if (suhosin_ng_reject_source(&source, "resolve_code")) {
			zend_string_release(resolved);
			return NULL;
		}
	}
	return resolved;
}

static zend_result suhosin_ng_open(zend_file_handle *handle, const suhosin_ng_code_hooks *next)
{
	if (!suhosin_ng_active_policy()->code_root_count) {
		return next->open(handle);
	}
	suhosin_ng_source source = suhosin_ng_check_handle(handle);
	if (suhosin_ng_reject_source(&source, "open_code")) {
		return FAILURE;
	}
	zend_result ret = next->open(handle);
	if (ret == SUCCESS && !source.reason) {
		source = suhosin_ng_check_handle(handle);
		if (suhosin_ng_reject_source(&source, "open_code")) {
			zend_string *filename = zend_string_copy(handle->filename);
			zend_destroy_file_handle(handle);
			zend_stream_init_filename_ex(handle, filename);
			zend_string_release(filename);
			return FAILURE;
		}
	}
	return ret;
}

static zend_op_array *suhosin_ng_compile(zend_file_handle *handle, int type, const suhosin_ng_code_hooks *next)
{
	if (suhosin_ng_initial_input_denied()) {
		return NULL;
	}
	if (!suhosin_ng_active_policy()->code_root_count) {
		return next->compile(handle, type);
	}
	suhosin_ng_source source = suhosin_ng_check_handle(handle);
	if (suhosin_ng_reject_source(&source, "compile_code")) {
		return NULL;
	}
	zend_op_array *op_array = next->compile(handle, type);
	if (op_array && !source.reason) {
		/* Treat a mismatch in the compiler's reported object as an invariant
		 * failure, not a catchable denial after the compiler may have linked code. */
		source = suhosin_ng_check_source(op_array->filename, true);
		if (source.reason && suhosin_ng_reject_source(&source, "compiled_code")) {
			zend_error_noreturn(E_ERROR, "suhosin-ng: inconsistent compiled source");
		}
	}
	return op_array;
}

static zend_string *suhosin_ng_inner_resolve(zend_string *filename)
{
	return suhosin_ng_resolve(filename, &original_hooks);
}

static zend_string *suhosin_ng_outer_resolve(zend_string *filename)
{
	return suhosin_ng_resolve(filename, &runtime_hooks);
}

static zend_result suhosin_ng_inner_open(zend_file_handle *handle)
{
	return suhosin_ng_open(handle, &original_hooks);
}

static zend_result suhosin_ng_outer_open(zend_file_handle *handle)
{
	return suhosin_ng_open(handle, &runtime_hooks);
}

static zend_op_array *suhosin_ng_inner_compile(zend_file_handle *handle, int type)
{
	return suhosin_ng_compile(handle, type, &original_hooks);
}

static zend_op_array *suhosin_ng_outer_compile(zend_file_handle *handle, int type)
{
	return suhosin_ng_compile(handle, type, &runtime_hooks);
}

static ZEND_NAMED_FUNCTION(suhosin_ng_precompile)
{
	if (suhosin_ng_initial_input_denied()) {
		RETURN_FALSE;
	}
	if (suhosin_ng_active_policy()->code_root_count && ZEND_NUM_ARGS() == 1) {
		zval *arg = ZEND_CALL_ARG(execute_data, 1);
		ZVAL_DEREF(arg);
		suhosin_ng_source source = suhosin_ng_check_source(Z_TYPE_P(arg) == IS_STRING ? Z_STR_P(arg) : NULL, false);
		if (suhosin_ng_reject_source(&source, "opcache_compile_file")) {
			RETURN_THROWS();
		}
	}
	original_precompile(INTERNAL_FUNCTION_PARAM_PASSTHRU);
}

static suhosin_ng_code_hooks suhosin_ng_current_hooks(void)
{
	return (suhosin_ng_code_hooks) { zend_compile_file, zend_stream_open_function, zend_resolve_path };
}

static bool suhosin_ng_stock_phar(void)
{
	const char *version = zend_get_module_version("Phar");
	zend_class_entry *ce = zend_hash_str_find_ptr(CG(class_table), ZEND_STRL("phar"));
	zend_function *stub = ce ? zend_hash_str_find_ptr(&ce->function_table, ZEND_STRL("getstub")) : NULL;
	Dl_info method, compiler, resolver;

	return version && !strcmp(version, PHP_VERSION) && stub && stub->type == ZEND_INTERNAL_FUNCTION
		&& dladdr((const void *) stub->internal_function.handler, &method)
		&& dladdr((const void *) original_hooks.compile, &compiler)
		&& dladdr((const void *) original_hooks.resolve, &resolver)
		&& compiler.dli_fbase == method.dli_fbase && resolver.dli_fbase == method.dli_fbase;
}

const char *suhosin_ng_code_install(const suhosin_ng_policy *policy)
{
	original_hooks = suhosin_ng_current_hooks();
	if (!policy->code_root_count && (policy->engine || !policy->http.size)) {
		return NULL;
	}
	defer_root_permissions = geteuid() == 0 && !strcmp(sapi_module.name, "fpm-fcgi");
	atomic_store_explicit(&checked_worker, 0, memory_order_relaxed);
	phar_compiler = original_hooks.compile != compile_file && suhosin_ng_stock_phar();
	if ((!phar_compiler && original_hooks.compile != compile_file) || !original_hooks.open || !original_hooks.resolve) {
		return "conflicting file compiler, stream opener or resolver";
	}
	if (policy->engine) {
		return NULL;
	}
	zend_function *precompile = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("opcache_compile_file"));
	if (precompile) {
		if (precompile->type != ZEND_INTERNAL_FUNCTION || precompile->internal_function.frameless_function_infos) {
			return "unavailable opcache_compile_file adapter";
		}
		original_precompile = precompile->internal_function.handler;
		precompile->internal_function.handler = suhosin_ng_precompile;
	}
	zend_compile_file = suhosin_ng_inner_compile;
	zend_stream_open_function = suhosin_ng_inner_open;
	zend_resolve_path = suhosin_ng_inner_resolve;
	policy_hooks_ready = true;
	return NULL;
}

void suhosin_ng_code_before_startup(void)
{
	if (policy_hooks_ready && (zend_compile_file != suhosin_ng_inner_compile
			|| zend_stream_open_function != suhosin_ng_inner_open || zend_resolve_path != suhosin_ng_inner_resolve)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: conflicting code provenance hooks before OPcache startup");
	}
}

void suhosin_ng_code_after_startup(bool expect_opcache)
{
	runtime_hooks = suhosin_ng_current_hooks();
	opcache_active = expect_opcache && runtime_hooks.compile !=
		(policy_hooks_ready ? suhosin_ng_inner_compile : original_hooks.compile);
	if (policy_hooks_ready) {
		bool replaced_compile = runtime_hooks.compile != suhosin_ng_inner_compile;
		bool replaced_open = runtime_hooks.open != suhosin_ng_inner_open;
		bool replaced_resolve = runtime_hooks.resolve != suhosin_ng_inner_resolve;
		if (replaced_compile != expect_opcache || replaced_open != expect_opcache || replaced_resolve != expect_opcache) {
			zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: unexpected OPcache file hook state");
		}
		if (expect_opcache) {
			zend_compile_file = suhosin_ng_outer_compile;
			zend_stream_open_function = suhosin_ng_outer_open;
			zend_resolve_path = suhosin_ng_outer_resolve;
		}
	}
	runtime_hooks_ready = true;
}

void suhosin_ng_code_verify(void)
{
	if (!policy_hooks_ready || !runtime_hooks_ready) {
		/* OPcache may have temporarily put its preload compiler over the
		 * inner hooks while starting the preload request. */
		return;
	}
	if (zend_compile_file != (opcache_active ? suhosin_ng_outer_compile : suhosin_ng_inner_compile)
			|| zend_stream_open_function != (opcache_active ? suhosin_ng_outer_open : suhosin_ng_inner_open)
			|| zend_resolve_path != (opcache_active ? suhosin_ng_outer_resolve : suhosin_ng_inner_resolve)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: code provenance hook replaced");
	}
	zend_function *precompile = zend_hash_str_find_ptr(CG(function_table), ZEND_STRL("opcache_compile_file"));
	if (precompile && (precompile->type != ZEND_INTERNAL_FUNCTION
			|| precompile->internal_function.handler != suhosin_ng_precompile)) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: opcache_compile_file adapter replaced");
	}
}

void suhosin_ng_code_activate(void)
{
	if (!runtime_hooks_ready || !defer_root_permissions) {
		return;
	}
	/* A root master cannot test the pool identity's access before forking. */
	uint64_t worker = ((uint64_t) (uint32_t) getpid() << 32) | (uint32_t) geteuid();
	if (atomic_load_explicit(&checked_worker, memory_order_relaxed) == worker) {
		return;
	}
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	for (uint32_t i = 0; i < policy->code_root_count; i++) {
		const char *error = suhosin_ng_code_root_check(policy->code_roots[i], false);
		if (error) {
			zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: %s", error);
		}
	}
	atomic_store_explicit(&checked_worker, worker, memory_order_relaxed);
}

void suhosin_ng_code_restore(void)
{
	if (zend_compile_file == suhosin_ng_inner_compile || zend_compile_file == suhosin_ng_outer_compile) {
		zend_compile_file = original_hooks.compile;
	}
	if (zend_stream_open_function == suhosin_ng_inner_open || zend_stream_open_function == suhosin_ng_outer_open) {
		zend_stream_open_function = original_hooks.open;
	}
	if (zend_resolve_path == suhosin_ng_inner_resolve || zend_resolve_path == suhosin_ng_outer_resolve) {
		zend_resolve_path = original_hooks.resolve;
	}
	policy_hooks_ready = false;
	runtime_hooks_ready = false;
	original_precompile = NULL;
	opcache_jit_status = NULL;
	opcache_active = false;
}

static bool suhosin_ng_actual_jit(void)
{
	if (!opcache_active || !opcache_jit_status) {
		return false;
	}
	zval status;
	array_init(&status);
	opcache_jit_status(&status);
	const zval *jit = zend_hash_str_find(Z_ARRVAL(status), ZEND_STRL("jit"));
	const zval *on = jit && Z_TYPE_P(jit) == IS_ARRAY ? zend_hash_str_find(Z_ARRVAL_P(jit), ZEND_STRL("on")) : NULL;
	bool enabled = on && Z_TYPE_P(on) == IS_TRUE;
	zval_ptr_dtor(&status);
	return enabled;
}

void suhosin_ng_opcache_check(bool require_jit, bool expect_opcache, bool preload)
{
	preload_active = preload && opcache_active;
	if (opcache_active) {
		opcache_jit_status = dlsym(RTLD_DEFAULT, "zend_jit_status");
	}
	if (preload && !opcache_active) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: configured preload requires active OPcache");
	}
	if (require_jit && (!expect_opcache || !suhosin_ng_actual_jit())) {
		zend_error_noreturn(E_CORE_ERROR, "suhosin-ng: configured JIT is not active");
	}
}

void suhosin_ng_opcache_info(void)
{
	php_info_print_table_row(2, "Shared-memory OPcache", opcache_active && zend_ini_bool_literal("opcache.enable") ? "active" : "off");
	php_info_print_table_row(2, "JIT", suhosin_ng_actual_jit() ? "on" : "off");
	php_info_print_table_row(2, "Preloading", preload_active ? "configured and started" : "off");
	const suhosin_ng_policy *policy = suhosin_ng_active_policy();
	if (policy->code_root_count) {
		php_info_print_table_row(2, "Local code provenance", policy->observe ? "observe only" : "enforced");
	}
}
