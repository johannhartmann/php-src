# suhosin-ng development and operations handbook

## Release scope

The package recipe targets Linux, PHP 8.6.0 and the named ABI. It builds
the CLI and FPM SAPIs with Session, FFI and PCNTL. The `extension` profile
uses stock PHP. The `engine` profile applies the ordered P1–P4 patches.
Both build the module with `phpize` from the exact packaged PHP build.
The recipe accepts AArch64 and x86-64, with NTS or ZTS selected explicitly.
That is a build interface, not a claim that every combination has passed
release qualification.

The runtime bundle contains PHP, the Zend module, checksums, examples
and the launcher. It does not contain application code or writable
session data. Runtime dependencies are the Linux loader, libc, libffi,
and Python 3.11 or newer for the launcher. Use the same distribution
baseline and compatible shared-library versions when deploying a build.

## Rebuild

Obtain the official PHP 8.6.0 release archive and a separate stock PHP
8.6.0 CLI for code generation. Use GNU make, GNU tar, xz, a C compiler,
the matching development headers for libffi, GNU Autoconf, Bison, Git and
re2c. Build the engine profile as follows.

```sh
RE2C=/path/to/re2c ext/suhosin-ng/release/build.sh \
  /path/to/php-8.6.0.tar.xz /path/to/stock-php engine nts /path/to/output
```

The recipe checks the release archive checksum before extraction, applies
patches in order, regenerates the PHP sources and compiles in parallel.
Use the same source, compiler, system headers, tools, compiler flags and
`SOURCE_DATE_EPOCH` to reproduce a bundle. The manifest records the build
tools, PHP configure options and digests for the extension sources and
packaged files. An archive digest is an integrity check, not a
publisher signature. Record the approved archive digest in your release
system separately from the archive itself.

## Deploy

Extract the verified archive into a new versioned directory owned by the
deployment administrator. Keep the bundle, policy and configuration
read-only for the application identity. Put versioned application code in
administratively immutable roots. Keep session, upload and log paths
outside those roots. Never share an FPM master or OPcache instance
between different policies.

Choose the profile's example policy and edit a copy for the deployment.
The Session example INI contains the baseline settings expected by the
example engine policy. The rules do not silently correct a contradictory
startup value. An enforcing instance with dynamic strings denied must
run PHP script files rather than using the CLI's `-r` argument.

Seal the PHP INI, policy and FPM configuration together with the selected
bundle. Run the preflight under the service identity, with access to
the same policy, configuration and application paths.

```sh
/opt/suhosin-ng/current/bin/suhosin-ng seal /etc/suhosin-ng/deployment.json \
  --policy /etc/suhosin-ng/policy.json --php-ini /etc/suhosin-ng/php.ini \
  --fpm-config /etc/suhosin-ng/fpm.conf
/opt/suhosin-ng/current/bin/suhosin-ng check /etc/suhosin-ng/deployment.json
```

Use `--mode observe` for the diagnostic profile. Use `--require-jit` when
the deployment requires a running function or tracing JIT. For the CLI,
omit `--fpm-config` and use `suhosin-ng run deployment.json /path/to/script.php`
with optional script arguments.

The launcher hashes the bundle and the chosen deployment files before
execution. It suppresses ambient PHP INI scanning, loads the exact
packaged module as a Zend extension and checks the actual PHP/SAPI and
Zend build, module version, profile, mode, patch ABI and effective policy
fingerprint. It captures OPcache and JIT diagnostics. All preflight probes
disable preloading, including FPM's configuration dump and pool checks.
`seal` and `check` do not establish that the configured preload script can
run. The real PHP startup uses the sealed configuration unchanged and
performs the normal preload and code-policy checks. Reseal existing locks
after a package upgrade.
It also runs the native FPM configuration test, hashes its expanded pool
configuration, and preflights the pools' protected PHP settings. Configure
module loads in the master PHP INI rather than loading them from a pool
after the master checks. These
checks catch the PHP loader's ability to continue after a missing or
incompatible extension. A warning during the module probe fails preflight.
The extension independently checks the required native modules, policy,
hook compatibility and event channel.

A sample systemd unit is included in `examples/suhosin-ng.service`. It
expects a dedicated `suhosin-ng` service identity. Adapt the user, group and
frontend socket permissions to the host before enabling it. The unit runs
preflight before the service starts. FPM serves no requests through this
launcher until the startup checks have passed. Keep the frontend's normal
FPM worker readiness checks as well. A valid PHP startup is not an
application health check.

The extension logs structured events on native stderr. `source` is a
`sha256:` digest of the PHP executor's current absolute source name, not a
file-content hash. It is `null` when the executor has no such source, for
example when a request is rejected before PHP code runs. Numeric denials
with an available measurement include `limit` and `observed`. A parser may
report the minimum measured work implied by a container, or the effective
limit after combining PHP's native limit and policy. Counts too large to
represent saturate at the unsigned 64-bit maximum. Request payloads and
raw paths are not included. An unavailable or
full channel does not turn a denial into an allow. Observe mode records the
same policy decision and delegates to native PHP. Existing serialized
sessions from observe mode may need migration before enabling enforcement.

## Roll back

Store the last approved archive, deployment lock, policy, PHP and FPM INIs
and matching immutable application code together. Stop the old instance,
select the whole previous set and check it before starting a new master.
Do not swap only the module, edited policy or application code into a warm
instance. A mismatched deployment lock must fail rather than reconstruct
a mixed release.

## Verify the build

Use the repository's PHPT and FPM integration tests and record the precise
PHP fork, architecture, ABI, SAPI and OPcache/JIT settings. The package check
is not a substitute for matrix qualification, the sanitizer and fuzzing
checks, or workload-specific performance measurements.
