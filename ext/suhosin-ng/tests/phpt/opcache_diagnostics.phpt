--TEST--
suhosin-ng verifies the required JIT state and rejects OPcache file-cache configuration before startup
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
$base = ['opcache.enable_cli' => '1', 'opcache.jit' => 'tracing', 'suhosin-ng.require_jit' => '1'];
[$exit, $stdout] = suhosinChild(['--ri', 'suhosin-ng'], $base + ['opcache.jit_buffer_size' => '16M']);
var_dump($exit === 0 && str_contains($stdout, 'Shared-memory OPcache => active') && str_contains($stdout, 'JIT => on'));
[$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], $base + ['opcache.jit_buffer_size' => '0']);
var_dump($exit !== 0 && !str_contains($stdout, 'support => active') && str_contains($stderr, 'configured JIT is not active'));
[$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], ['opcache.file_cache' => sys_get_temp_dir()]);
var_dump($exit !== 0 && !str_contains($stdout, 'support => active') && str_contains($stderr, 'OPcache file cache is not supported'));
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
