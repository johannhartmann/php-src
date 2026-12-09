# Package qualification record

This record covers the Linux AArch64 package checks for PHP 8.6.0 and
suhosin-ng 0.10.0-dev. It is not a declaration of full release readiness.
The PHP master port is recorded separately below.

| Packaged variant | Package startup and real FPM worker | Extension PHPT |
| --- | --- | --- |
| Stock PHP, NTS | Passed | 16 passed, 2 Engine-only tests skipped |
| Stock PHP, ZTS | Passed | 16 passed, 2 Engine-only tests skipped |
| Patched PHP, NTS | Passed | 18 passed |
| Patched PHP, ZTS | Passed | 18 passed |

The package integration test checks the actual CLI and FPM policy
behavior, required JIT, refusal of an incompatible pool configuration,
a changed included pool configuration, policy or module changes, an
incompatible deployment lock, and PHP's response to a malformed Zend
module. The positive FPM test reaches a real worker after preflight.
Run it against a bundle from the [build recipe](../release/build.sh).

```sh
python3 ext/suhosin-ng/tests/integration/release/package.py /path/to/bundle.tar.xz
```

An earlier packaged Engine NTS runtime also passed the code-provenance
test with local immutable roots, warm OPcache and preloading in CLI and
FPM. For the current four package variants, a separate FPM launcher check
under an unprivileged service identity recorded zero executions of the
configured preload scripts during `seal` and `check`, then exactly one
execution of the master preload script during `run` and none of the pool
probe script.

For the earlier package revision before the resource-rule changes, two
clean Engine NTS builds from the same toolchain and official PHP
tarball produced byte-identical archives with SHA-256
`41a5347a547ceeda146e203f50bbdec33b8bc348b99870876896e7bb0de7328a`.
This checks same-toolchain
reproducibility on this architecture, not compatibility across toolchains
or reproducibility of the other variants. Verify the archive digest with
its generated `.sha256` file. The internal manifest verifies each member.

The [AArch64 performance report](performance.md) covers the Engine
baseline and guarded workloads on both ABIs. Native x86-64 hardware and
production workload measurements are still open. The separate
development-tree TPDE quick tier is unavailable on this AArch64 host and
was not counted as a pass.

## AArch64 resource and sanitizer checks

The combined ASan/UBSan NTS build reproduced a 64-byte leak in the two
temporary property names allocated during suhosin-ng module startup.
The stock executable and the patched executable without the module did
not reproduce it on normal startup. After releasing those names, module
startup and shutdown finished without a sanitizer report.

The FPM corpus passed with leak detection enabled on both seeds
`20261209` and `20261210`, with 1,313 cases per seed, in NTS and ZTS.
With patch 0005 and event metadata enabled, both Engine sanitizer builds
passed 16 PHPTs and skipped two JIT-dependent tests because those builds
disable JIT. The two positive event PHPTs and the native FPM form checks
with measurement assertions completed without a sanitizer report, as did
ordinary module startup and shutdown. Without the module loaded, the
PHP Core serialization and Session suites had the same baseline and
patched results on both ABIs, with 447 passes and 24 skips per ABI.
The FPM memory check used an actual allocation to verify that the
administrative maximum-memory setter cannot raise the fixed soft limit
in enforce mode.

The full sanitizer PHPT logs are not empty. Each ABI produced 31
LeakSanitizer reports with the same allocation stacks and total as an
intentionally aborted startup with a missing policy (30,640 bytes in
766 allocations). A stock NTS build without suhosin-ng also reported
comparable startup leaks when forced to abort on a missing preload file.
The full PHPT reports contained no UB diagnostics. These checks do not
qualify additional corpora or x86-64 sanitizers.

## x86-64 package checks under emulation

The four current packages were cross-built on AArch64 with Debian's
x86-64 GCC. Their source and patch hashes were checked against this
revision. The packaged x86-64 binaries were executed in an x86-64 Debian
container under QEMU user-mode emulation.

| Packaged variant | Package startup and real FPM worker | Extension PHPT |
| --- | --- | --- |
| Stock PHP, NTS | Passed | 16 passed, 2 Engine-only tests skipped |
| Stock PHP, ZTS | Passed | 16 passed, 2 Engine-only tests skipped |
| Patched PHP, NTS | Passed | 18 passed |
| Patched PHP, ZTS | Passed | 18 passed |

All package checks included a required-JIT startup and a live FPM
request. The integration checks also asserted the new numeric values in
HTTP events in both profiles. In all four packages, a separate launcher
test confirmed that `seal` and `check` did not execute preload code and
that `run` executed the master preload script once. These are execution
checks under emulation, not evidence for performance or behavior on
native x86-64 hardware.

## PHP master port on AArch64

The in-tree port targets PHP `8.7.0-dev` at upstream base `f549e5bbc6f`.
On NTS the Engine passed all 18 extension PHPTs, both JIT modes, and the
FPM checks for HTTP parsing, uploads, native data, sessions and cached
code. The stock `extension` profile passed 16 PHPTs and skipped the two
Engine-only tests. With no module loaded, the selected Core suites matched
unmodified upstream at 1,489 passes, 61 skips and no failures.

On ZTS the ASan/UBSan build passed 16 extension PHPTs and skipped two
JIT-only tests. The two-seed FPM corpus passed with leak detection enabled
(1,313 cases per seed). Normal startup and the isolated event and HTTP
checks had no sanitizer reports. The full PHPT run had 31 LeakSanitizer
reports with the same allocation stacks and total as the intentional fatal
startup baseline. No UB diagnostics were reported.

The PHP 8.6.0 patch files were not changed. The 8.6.0 Engine package was
rebuilt from the configured 8.7.0-dev checkout and passed its package
checks. A separately built 8.6.0 module passed 18 Engine and 16 stock PHPTs,
with the two Engine-only tests skipped on stock PHP.
