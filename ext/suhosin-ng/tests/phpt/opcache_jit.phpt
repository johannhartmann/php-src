--TEST--
suhosin-ng preserves enabled OPcache JIT and denies string compilation in hot code
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
require __DIR__ . '/child.inc';
[$exit, $stdout] = suhosinChild(['-r', 'echo (int) (opcache_get_status(false)["jit"]["on"] ?? false);'], [
    'opcache.enable_cli' => 1,
    'opcache.jit' => 'tracing',
    'opcache.jit_buffer_size' => '16M',
], load: false);
if ($exit !== 0 || $stdout !== '1') die('skip OPcache JIT not available');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$file = tempnam(sys_get_temp_dir(), 'suhosin');
file_put_contents($file, <<<'PHP'
<?php
function runString(): int {
    try { return eval('return 42;'); }
    catch (SuhosinNg\Violation $e) { return 1; }
}
$sum = 0;
for ($i = 0; $i < 300; $i++) {
    $sum += runString();
}
echo 'jit=', (int) opcache_get_status(false)['jit']['on'], ' sum=', $sum, "\n";
PHP);
try {
    foreach (['tracing', 'function'] as $mode) {
        [$exit, $stdout, $stderr] = suhosinChild([$file], [
            'opcache.enable_cli' => 1,
            'opcache.jit' => $mode,
            'opcache.jit_buffer_size' => '16M',
            'opcache.file_update_protection' => 0,
            'opcache.jit_hot_func' => 2,
            'opcache.jit_hot_loop' => 2,
        ]);
        echo "$mode exit=$exit $stdout";
        echo 'events=', count(suhosinEvents($stderr)), "\n";
    }
} finally {
    unlink($file);
}
?>
--EXPECT--
tracing exit=0 jit=1 sum=300
events=5
function exit=0 jit=1 sum=300
events=5
