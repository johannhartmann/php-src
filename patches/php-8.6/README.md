# suhosin-ng Core patches for PHP 8.6

The current patch series targets the official PHP **8.6.0** release source. It is
separate from the 8.7/TPDE development tree. The release tarball
`php-8.6.0.tar.xz` used for verification has SHA-256
`5f84beaa3d763aee1e4feed99bf54ec692c383b322e25626807b589238c3a087`.

On the `PHP-8.6-suhosin-ng` branch these patches are already applied to the
`php-8.6.0` tag. The original patch files remain here for applying to a fresh
upstream release tree, including the package and sanitizer build recipes.
For a direct branch build, see the [extension build instructions](../../ext/suhosin-ng/README.md#build-and-load).

| Patch | Scope |
| --- | --- |
| [0001](0001-p1-mediated-calls.patch) | P1 call selection and mediation in the compiler, optimizer, VM, C dispatcher, generators and stock Zend JIT |
| [0002](0002-p2-code-admission.patch) | P2 early code-source checks and opened or shared-memory script admission |
| [0003](0003-p3-form-budgets.patch) | P3 native query, cookie, body, form-field and multipart budgets |
| [0004](0004-p4-native-data.patch) | P4 native deserialization and built-in session read and commit checks |
| [0005](0005-event-measurements.patch) | Numeric event measurements from the P3 and P4 decision points |

Apply the patches in order to the release source. Use a separate, unmodified
PHP CLI to regenerate the VM and re2c to regenerate the scanner. Generated
files are not included in the patches.

```sh
git apply --check /path/to/project/patches/php-8.6/0001-p1-mediated-calls.patch
git apply /path/to/project/patches/php-8.6/0001-p1-mediated-calls.patch
git apply --check /path/to/project/patches/php-8.6/0002-p2-code-admission.patch
git apply /path/to/project/patches/php-8.6/0002-p2-code-admission.patch
git apply --check /path/to/project/patches/php-8.6/0003-p3-form-budgets.patch
git apply /path/to/project/patches/php-8.6/0003-p3-form-budgets.patch
git apply --check /path/to/project/patches/php-8.6/0004-p4-native-data.patch
git apply /path/to/project/patches/php-8.6/0004-p4-native-data.patch
git apply --check /path/to/project/patches/php-8.6/0005-event-measurements.patch
git apply /path/to/project/patches/php-8.6/0005-event-measurements.patch
/path/to/stock-php -n Zend/zend_vm_gen.php
re2c --no-generation-date -W --case-inverted -cbdFt Zend/zend_language_scanner_defs.h \
  -oZend/zend_language_scanner.c Zend/zend_language_scanner.l
re2c --no-generation-date -W -b -o ext/standard/var_unserializer.c ext/standard/var_unserializer.re
./configure --disable-all --enable-cli --enable-fpm --without-pear --prefix=/path/to/install
make -j"$(nproc)"
make install
```

The P1 consumer registers during the Zend startup window, before the compiler
and OPcache can use the selection. The engine copies the callback table and
rejects subsequent registration. It stores a policy-local numeric selector
in the existing function flag word without adding fields or cache pointers.
The fingerprint participates in the Zend system ID. A build with no registered
consumer does not mark calls. The extension discovers the optional ABI at
startup without a required loader symbol.

P2 adds a separate startup-only registration API without changing the P1
version or a public PHP structure layout. Fresh files are admitted before
compilation, using the opened handle. Their main op-array carries an admission
bit. OPcache verifies that bit and the script identity before loading its
function and class tables, then calls the cache object policy. It also checks
reuse when another worker wins a concurrent cache insertion. The admission
bit contains no process-specific address. Registration contributes the P2
policy and instrumentation version to the Zend system ID. P2 does not support
the persistent file cache. Preloaded files are checked before compilation
and the preload optimizer keeps includes that still need a runtime decision.

The P2 integration test compares the installed header
`Zend/zend_suhosin_abi.h` with the canonical
[`ext/suhosin-ng/zend/call_abi.h`](../../ext/suhosin-ng/zend/call_abi.h).
The P1 test also compares a sample of public PHP structure sizes and offsets
with a matching stock build.

```sh
python3 ext/suhosin-ng/tests/integration/p1/run.py /path/to/patched/php /path/to/patched/php-config \
  --stock-php-config /path/to/stock/php-config
python3 ext/suhosin-ng/tests/integration/p2/run.py /path/to/patched/php /path/to/patched/php-config \
  --fpm /path/to/patched/php-fpm
python3 ext/suhosin-ng/tests/integration/code_provenance.py /path/to/patched/php \
  /path/to/suhosin-ng.so --fpm /path/to/patched/php-fpm --engine
```

P3 adds ABI v3 without changing the existing v1 or v2 structures or
the public SAPI global layout. The core copies registered limits at Zend
startup. HTTP state is reset for each request and explicit parses keep
their failure separate from the initial request. The native variable
registrar tracks the key path selected by PHP, so equivalent spellings
can be distinguished from identical repetitions. The multipart parser
accounts for discarded uploads, checks metadata and validates the closing
delimiter when required. Rejections are structured and do not depend on
PHP warning text. See the [extension tests](../../ext/suhosin-ng/README.md#phpt-checks)
for the FastCGI checks and the narrower stock-PHP adapter.

P4 adds ABI v4 for native data policy, with separate read and commit
capability bits. It extends an opaque unserialization context and introduces
no public PHP structure changes. The patch modifies the re2c source, not
the generated scanner. It checks built-in session formats in both directions
without changing their encoding. The extension requires both capabilities
before accepting the native parser policy.

Patch 0005 leaves the P3/P4 version numbers, API table layouts and base
contexts unchanged. On the patched core, a consumer can opt in by
registering the larger hook descriptor with a zero reserved field. Its check
callback receives a larger context only on a measured rejection. The base
is the first member and its `size` identifies the actual context. The throw
callback always receives just the original base context. Existing consumers
continue to receive the original context. A new consumer can fall back to
registering the original descriptor on a core without patch 0005. In that
case, native parser policy still applies and events omit unavailable counts.
