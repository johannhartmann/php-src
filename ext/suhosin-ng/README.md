# suhosin-ng

The `suhosin-ng` branch targets upstream PHP 8.7.0-dev on Linux. The
standalone extension and release recipes also support the pinned PHP 8.6.0
release. suhosin-ng covers dynamic string compilation, optional immutable
local code roots and the operation adapters below. The `engine` profile uses
P1 call mediation and P2 code admission with the matching Core patches.
P3 adds native HTTP form and multipart budgets. On stock PHP the extension
offers a narrower SAPI
field and upload-event adapter. P4 adds native deserialization and checks
built-in session formats on reads and commits. Both profiles can pin
effective Session configuration. P5 adds Core resource mediation and
expansion budgets. Release qualification is not complete.
Unknown or unsupported policy settings abort startup.

## Build and load

On the `suhosin-ng` branch the Core patches are already applied.
From the root of a fresh checkout, build PHP and the shared Zend extension
together.

```sh
./buildconf --force
./configure --disable-all --enable-cli --enable-fpm --enable-session --enable-pcntl \
  --with-ffi --disable-cgi --disable-phpdbg --without-pear --enable-suhosin-ng
make -j"$(nproc)"
```

The built CLI is `sapi/cli/php`, FPM is `sapi/fpm/php-fpm`, and the shared
extension is `modules/suhosin-ng.so`. Building the module does not load it
automatically. Use the INI settings below to load it at startup.
`make test` also omits it from automatic Zend extension loading because it
requires an explicit policy. The extension tests load it in their child
processes with test policies.

### Build against an existing PHP

Use the `phpize` and `php-config` from the exact PHP build that will load the
extension. Build from a clean source copy of this directory. Do not copy
object files or other generated files from a previous in-tree build.

```sh
/path/to/phpize
./configure --with-php-config=/path/to/php-config --enable-suhosin-ng
make -j"$(nproc)"
```

In the instance's startup configuration, use absolute paths:

```ini
zend_extension=/absolute/path/to/modules/suhosin-ng.so
suhosin-ng.policy_file=/absolute/path/to/policy.json
suhosin-ng.mode=enforce
suhosin-ng.log_target=stderr
```

Check the loaded module with `php --ri suhosin-ng`. Use the same startup INI
and PHP build as the service. In particular, PHP's loader can keep running
after rejecting a library before its startup callback. Loading via
`extension=` is unsupported.

The [development and operations handbook](docs/handbook.md) describes the
reproducible PHP and extension bundles, sealed deployments, FPM preflight
and rollback.

Start with [the example policy](example-extension.json). With `dynamic_strings`
set to `deny`, `enforce` blocks entry into the Zend string compiler and throws
`SuhosinNg\Violation` with `ruleId` and `reason` properties. This includes
`eval()` and PHP CLI's `-r` input. Run a PHP file to test or administer an
enforcing instance. `observe` emits `would_deny` events and preserves the
original behavior. The explicit `allow` decision preserves behavior without
emitting an event. Code text and argument values are not logged.

This build only starts on CLI or FPM. OPcache file cache and general
stream I/O policy are not supported. Native deserialization requires
the patched engine profile. The native event destination is the process's
startup stderr. A new policy requires restarting the relevant runtime
and using a separate OPcache instance.

## Optional PHP call depth

The `engine` profile accepts a positive integer `functions.max_depth`
alongside the explicit `default` and `deny` settings. It counts active
PHP function and method frames in the current Fiber, including named
internal calls. Top-level scripts and the synthetic Fiber boundary are
not counted. Generator activation is checked on P1's entry and resume
paths. A suspended generator does not consume an active frame.

With the option present, P1 also marks calls without individual deny
rules. That broadens the instrumentation and can prevent optimizations
such as folding a built-in call. Omit the option for selective mediation.
The limit is not a native C stack limit.

## Code provenance

The example leaves file compilation unchanged. To restrict it, use all three
code-source settings together:

```json
"code": {
  "dynamic_strings": "deny",
  "local_roots": ["/srv/app/releases/2026-12-09"],
  "require_immutable_roots": true,
  "non_file_sources": "deny"
}
```

Use canonical absolute directories. Publish code as an administrator or on a
read-only filesystem. The PHP identity must not be able to modify the code,
change its mode or replace any of the directory entries used to reach it.
When FPM starts as root, the master validates root names and the first request
in each worker checks them under that worker's effective identity.
Keep uploads, sessions and other writable data outside the roots. Stable
symlinks are supported when their resolved target is within a root. Files
read from standard input, non-file wrappers and PHAR archive code are not
admitted by this policy.

The policy applies to the main script, prepend and append files, includes,
preloading and `opcache_compile_file()`. In the `extension` profile it uses
PHP's existing hooks to check the source and verify the identity of already
opened files. In the `engine` profile P2 separates the source request from
admission of the concrete opened or cached script. This covers the native
SPL autoloader and both cold compilation and warm OPcache without replacing
PHP's compile or stream hooks in the extension. FPM can reject a primary
source with a 403 before PHP has entered the script.

The CLI may open the main file before the code check. Separate path checking
and opening do not make an administrative replacement race safe. Publish a
new immutable release and start new PHP processes for it.

Preloading is supported with configured code roots and enabled shared-memory
OPcache. Set `suhosin-ng.require_jit=1` to fail startup unless `function` or
`tracing` JIT is configured and actually active. `php --ri suhosin-ng`
reports OPcache, JIT and preload state.

## Engine profile

Use the already-patched branch to select `"profile": "engine"` on PHP
8.7.0-dev. For a PHP 8.6.0 release build, use the
[versioned PHP 8.6.0 patches](../../patches/php-8.6/README.md). On a stock
build use the `extension` profile and a module built for that PHP ABI and
build variant.
Requesting `engine` without both P1 and P2 is a fatal startup error.

## Resource boundaries and expansion budgets

The engine profile can deny Core-mediated local filesystem access, network
connect or listen operations, process creation and execution, and environment
access. Omitted resource classes keep PHP's normal behavior. Decisions are
fixed at process startup; denials occur before the external operation and use
the affected PHP function's normal failure result.

```json
"resources": {
  "filesystem_read": "allow",
  "filesystem_write": "deny",
  "network_connect": "deny",
  "network_listen": "deny",
  "process_exec": "deny",
  "environment_read": "allow",
  "environment_write": "deny"
}
```

Expansion budgets charge bytes actually produced by zlib and bzip2 stream
filters, `bzdecompress()`, and ZIP or Phar extraction. The operation limits
are cumulative within one decompression or extraction call. The optional
request limit combines all charged expansion output in the request. `null`
or an omitted field disables that limit.

```json
"expansion": {
  "decompression_bytes": 16777216,
  "archive_bytes": 67108864,
  "request_bytes": 134217728
}
```

ZIP and Phar extraction use the same Linux directory-descriptor primitive.
Archive names must already be normalized relative paths. Absolute paths,
`.` and `..` components are rejected, and every destination component is
opened without following symlinks. Unsupported platforms fail these secure
extraction operations closed.

Use `functions` to select exact function or declaring implementation names:

```json
"functions": {
  "default": "allow",
  "deny": [
    "App\\Legacy::run",
    {"target": "App\\read", "argument": 1, "prefix": "private-"}
  ]
}
```

Names match case-insensitively. A string entry always denies that
implementation, including an inherited method or an alias of a selected
trait implementation. An object entry denies the configured one-based
argument's byte prefix. A missing or non-string argument denies with
`context_unavailable` without coercion. Unselected functions retain their
normal behavior. Generator selections apply on body entry, resume and forced
close, not object creation. These rules do not mediate arbitrary native C
calls made outside the Zend call machinery. Call-depth limits are not yet
available.

## Native HTTP form budgets

In the `engine` profile an `http_input` block with active limits uses the
P3 Core API. The native parsers charge raw query, cookie and body bytes
and limit decoded field size, field count and nesting. Form field
rules apply both to URL-encoded bodies and to fields in multipart bodies,
including explicit `request_parse_body()` calls. Explicit options can set
stricter limits but do not increase the policy budget.

```json
"http_input": {
  "query_raw_bytes": 16384,
  "cookie_raw_bytes": 8192,
  "body_raw_bytes": 33554432,
  "get": {"fields": 256, "name_bytes": 256, "value_bytes": 8192, "decoded_bytes": 1048576, "depth": 16},
  "post": {"fields": 1024, "name_bytes": 256, "value_bytes": 65536, "decoded_bytes": 8388608, "depth": 16},
  "cookie": {"fields": 64, "depth": 1},
  "duplicate_scalar_paths": "deny",
  "scalar_array_collisions": "deny",
  "multipart": {
    "parts": 1032,
    "files": 8,
    "file_bytes": 8388608,
    "files_total_bytes": 25165824,
    "header_bytes_per_part": 8192,
    "field_name_bytes": 256,
    "filename_bytes": 255,
    "incomplete": "reject"
  }
}
```

Zero is a hard limit. An omitted or `null` numeric limit leaves PHP's
native limit in effect. PHP's actual field resolution determines which
paths collide. One rule covers duplicate scalar assignments while
distinguishing original spellings that normalize to the same path.
Appending with `a[]` is not a duplicate assignment.
The multipart parser counts payload bytes even for files that PHP
discards. It counts every parsed part, upload attempts and raw header
bytes including line endings, and checks decoded names and filenames.
In `enforce`, FPM rejects initial size or count violations with HTTP 413
and rejected input structure with HTTP 400 before the main script.
For an explicit body parse denied by these rules,
`SuhosinNg\Violation` is thrown after releasing partial results and any
uploads created by that attempt. `observe` records the rule violation
without rejecting the operation.

POST budgets in either profile require `session.upload_progress.enabled=0`.
Use PHP's default SAPI field parser. Engine mode also requires the default
input filter.

### PHP without the Core patches

In the `extension` profile, `http_input` supports `fields`, `name_bytes`,
`value_bytes` and `decoded_bytes` for `get`, `cookie` and `post`. In
`multipart` it supports `files`, `file_bytes`, `files_total_bytes`,
`field_name_bytes` and `filename_bytes` as observed in the native
events. The adapters chain the existing PHP callbacks and reject a
detected initial violation before entering the main script, including a
cached script or configured prepend. They do not necessarily run before
other modules' request startup hooks.

These are checks at the available callbacks. They do not cover bytes
already allocated by the parser, uploads PHP skips before emitting an
event, or general atomic rejection of native parse errors. Raw byte and
structure rules, multipart part and header limits, and incomplete
multipart rejection require the `engine` profile.

## Native deserialization and session commits

The `engine` profile accepts `unserialize.native_parser` when the P4 data
API is present. It applies the same central limits to public
`unserialize()` calls, callers of PHP's native parser, and both directions
of the built-in `php_serialize`, `php` and `php_binary` session formats.
A different session serializer is refused in `enforce` when this policy
is active. `observe` reports that it cannot inspect that format.

```json
"unserialize": {
  "public_call": "allow",
  "input_bytes": 1048576,
  "native_parser": {
    "object_values": "deny",
    "input_bytes": 1048576,
    "depth": 32,
    "elements": 10000
  }
}
```

The native parser rejects regular objects, custom object representations,
enums and objects PHP would otherwise represent as incomplete classes.
It checks before resolving a class, so a denied object cannot trigger
autoload. The root is at depth zero. Array keys and reference tokens count
toward the element limit, but a referenced value is not traversed again.
A refused parse does not invoke queued deserialization methods. A refused
session load does not rewrite or destroy the stored data, and an explicit
`session_decode()` restores the previous session values.

The session writer checks objects before invoking `__serialize()`,
`__sleep()`, or a custom object serializer. It checks the resulting
structure and bytes before calling the storage handler, including on the
lazy-write timestamp path and when rotating an ID while preserving the old
record. A refusal leaves the persisted data unchanged. Explicit writes
throw `SuhosinNg\Violation` after closing the handler. A refusal during
request shutdown is logged and the commit is skipped without throwing.
In `observe` the native parser, serializer and storage handler retain
their original behavior, so already stored data may fail after switching
to `enforce`. No serialized format is changed.

## Session configuration

The optional `session` domain works with both profiles and requires the
PHP Session module. Omit a setting to leave it to PHP. The example uses
HTTPS. Copy the [policy](examples/session-policy.json) and
[PHP settings](examples/session.ini) as a starting point.

```json
"session": {
  "save_handlers": ["files"],
  "serializers": ["php_serialize"],
  "strict_ids": true,
  "cookie_secure": true,
  "cookie_httponly": true,
  "cookie_samesite": "Lax",
  "upload_progress": false
},
"ini": { "fixed": { "session.use_only_cookies": "1" } }
```

Set the matching values in the PHP configuration before loading the
extension. Use `session.save_handler=files`,
`session.serialize_handler=php_serialize`, `session.use_strict_mode=1`,
`session.cookie_secure=1`, `session.cookie_httponly=1`,
`session.cookie_samesite=Lax`, `session.upload_progress.enabled=0`, and
`session.use_only_cookies=1`. A conflicting startup value, including in an
FPM pool, is an error in both modes.

The adapter checks the native INI handlers and the effective
`session_start()` options before opening a session. This also covers
cookie settings changed through `session_set_cookie_params()`.
`session_set_save_handler()` selects PHP's `user` handler and is not
allowed if that name is absent from the configured list. With
`strict_ids: true`, the active handler must supply a real validation
callback. Application code remains responsible for the correctness of its
own callback. A class that overrides `SessionHandler::open()` cannot rely
on the inherited forwarding validator for this check.

`observe` reports later changes and lets PHP apply its own behavior.
For example, FastCGI administrator values can persist in that PHP-FPM
worker until replaced. These rules apply to the Session module's cookies,
not unrelated application cookies.

## Operation adapters

Omit a domain to leave it unchanged. `php --ri suhosin-ng` lists the installed
adapters and whether they are enforcing or observation-only.

- `process` uses `"default": "deny"`. It covers `exec`, `system`, `passthru`,
  `shell_exec` (including backticks), `popen`, `mail`, `mb_send_mail`,
  the mail mode of `error_log`, `proc_open`, `pcntl_exec`, and `pcntl_fork`.
  Shell commands are not eligible for an allow rule. The adapter does not
  mediate native process creation outside this catalog.
- A `process.allow` entry contains a canonical absolute `program`, an exact
  `args` list (excluding the program), a canonical absolute `cwd`, an `env`
  object of exact nonempty string assignments, and `descriptors` equal to
  `[["pipe", "r"], ["pipe", "w"], ["pipe", "w"]]`. A call must use the exact
  structured `proc_open` arguments, explicit environment (an empty array
  means no environment), and the three pipes. Configure only controlled
  executables and stable working directories. An allow rule delegates to
  native `proc_open` and does not limit the child after launch.
- `runtime_loading` accepts `allow` or `deny` per entry. `dl` refers to PHP's
  public loader where present. `ffi` requires the native FFI module and
  covers methods on the `FFI` class. `user_stream_wrappers` covers register
  (including its alias), unregister and restore. It is not a general
  stream-wrapper access rule.
- `unserialize.public_call` accepts `deny` or `allow`. With `allow`,
  `unserialize.input_bytes` is required. Optional `max_depth` limits the
  explicit positive `max_depth` argument in the call's options.
  `allowed_classes: false` requires the same explicit call option. The
  adapter never rewrites data or options. This is not a guarantee of
  scalar-only results and does not mediate session decoding.
- `ini.fixed` supports `allow_url_include` and `session.use_only_cookies`,
  with expected effective values written as `"0"` or `"1"`. A mismatch
  at startup is fatal in either mode. The Session extension is required for
  its directive. The runtime adapter also checks the corresponding
  `session_start()` option before the session is opened.
- `ini.fixed` also supports PHP's `memory_limit`, `max_memory_limit`,
  `memory_hard_limit_percent`, and `max_execution_time`. Use strings with
  PHP sizes such as `"96M"`, a percentage such as `"155"`, or decimal
  seconds such as `"15"`. Equivalent memory quantities are accepted.
  Setting `max_memory_limit` also changes PHP's effective soft limit, so
  the adapter checks that path when only `memory_limit` is fixed.
  `set_time_limit()` reaches the same time-setting INI hook. These
  rules retain PHP's memory and timeout semantics and do not limit
  process RSS or guarantee interruption of all native calls.

## PHPT checks

After an in-tree Engine build, run the extension's PHPTs from the source
root. The runner itself does not load suhosin-ng.

```sh
SUHOSIN_NG_TEST_EXTENSION="$PWD/modules/suhosin-ng.so" \
  SUHOSIN_NG_TEST_PATCHED=1 SUHOSIN_NG_TEST_P3=1 SUHOSIN_NG_TEST_P4=1 SUHOSIN_NG_TEST_MEASURED=1 \
  make test TESTS="-q -j$(nproc) ext/suhosin-ng/tests/phpt"
```

For a separate `phpize` build, use PHP's test runner directly.

```sh
export SUHOSIN_NG_TEST_EXTENSION="$PWD/modules/suhosin-ng.so"
export TEST_PHP_EXECUTABLE=/path/to/php
env -u PHP_INI_SCAN_DIR -u PHPRC "$TEST_PHP_EXECUTABLE" -n \
  /path/to/php-src-8.6.0/run-tests.php -q -j"$(nproc)" tests/phpt
```

The test runner itself is not loaded with the extension. Tests launch children
with explicit startup settings and check whether the original operation ran.
When testing with the P1 and P2 patches applied, also set `SUHOSIN_NG_TEST_PATCHED=1`.
Set `SUHOSIN_NG_TEST_P3=1` when P3 is applied and `SUHOSIN_NG_TEST_P4=1` when the P4 patch is applied.
Also set `SUHOSIN_NG_TEST_MEASURED=1` with patch 0005 to exercise native event measurements.

Run the same-worker FPM test with
`python3 tests/integration/fpm.py /path/to/php-fpm modules/suhosin-ng.so`.

Run the provenance integration with
`python3 tests/integration/code_provenance.py /path/to/php modules/suhosin-ng.so --fpm /path/to/php-fpm`.
It uses a Linux user namespace and subordinate UID/GID mappings to separate
the deployment owner from the PHP process without changing host permissions.

To verify the patched code paths, run both FPM test commands with `--engine`.
The [patch documentation](../../patches/php-8.6/README.md) lists the separate
native ABI and code admission tests.

To check native form budgets with real FastCGI requests, run
`python3 tests/integration/p3/forms.py /path/to/patched/php-fpm modules/suhosin-ng.so`.
Pass `--measurements` when verifying an Engine build with patch 0005.
Add `--php-config /path/to/patched/php-config` to also test the actual SAPI
byte count with a controlled native reader.

Multipart budgets and incomplete input can be exercised with
`python3 tests/integration/p3/multipart.py /path/to/patched/php-fpm modules/suhosin-ng.so`.
Use `tests/integration/p3/stock.py` with a stock PHP-FPM binary for the
patch-free adapters.

To verify native deserialization and session commits, run
`python3 tests/integration/p4/read.py /path/to/patched/php /path/to/stock/php modules/suhosin-ng.so`
and the same command with `write.py`. Add
`--fpm /path/to/patched/php-fpm` for repeated requests on the same worker.
The read test also accepts `--native-extras /path/to/patched/php-with-ipc`
for the `sysvmsg` and `sysvshm` readers.

Check Session pre-script configuration and the emitted cookie attributes
with `python3 tests/integration/p4/session.py /path/to/php-fpm modules/suhosin-ng.so`.
Pass `--engine` for the patched engine profile and `--stock-oracle /path/to/stock/php-fpm`
to verify native FastCGI configuration behavior.
