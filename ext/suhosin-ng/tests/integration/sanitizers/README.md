# ASan and UBSan checks for suhosin-ng

The recipe uses the pinned PHP 8.6.0 archive and a separate plain PHP
runner. Select `nts` or `zts` for both builds in a matched pair. The
combined sanitizer configuration disables the JIT. Test JIT in a
separate regular build. Run these commands from `ext/suhosin-ng`.

```sh
tests/integration/sanitizers/build.sh php-8.6.0.tar.xz /path/to/stock-php \
  stock /path/to/san-stock zts
tests/integration/sanitizers/build.sh php-8.6.0.tar.xz /path/to/stock-php \
  engine /path/to/san-engine zts
python3 tests/integration/sanitizers/corpus.py \
  --stock-fpm /path/to/san-stock/install/sbin/php-fpm \
  --engine-fpm /path/to/san-engine/install/sbin/php-fpm \
  --module /path/to/san-engine/extension/modules/suhosin-ng.so \
  --seed 20261209 --count 100
```

The corpus reuses each FPM worker, compares valid cases and observe
semantics with stock PHP, and fails on sanitizer diagnostics or an
abnormal worker shutdown. Leak detection is on by default.

Run the PHPTs using the plain PHP runner and the instrumented target
binary. Use php-src's `run-tests.php --asan` so it selects the
sanitizer-compatible Zend allocator settings. Keep the sanitizer logs
as separate evidence from the PHPT exit code. In the measured builds,
intentional fatal startup tests produced PHP Core LeakSanitizer reports
even when the equivalent stock process had no suhosin-ng module. Do
not disable leak detection in the live-worker corpus to accommodate that.

See the [qualification record](../../../docs/qualification.md) for the
observed results and limits of the current coverage.
