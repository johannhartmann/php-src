--TEST--
suhosin-ng covers FFI entries and process-control entry points in builds that load them
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (!extension_loaded('ffi') || !extension_loaded('pcntl')) die('skip FFI or pcntl not loaded');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'runtime_loading' => ['ffi' => 'deny'],
    'process' => ['default' => 'deny', 'allow' => []],
]);
$script = suhosinScript(<<<'PHP'
foreach ([
    static fn() => FFI::cdef('typedef int fixture;'),
    Closure::fromCallable([FFI::class, 'new']),
    static fn() => (new ReflectionMethod(FFI::class, 'type'))->invoke(null, 'int'),
    static fn() => pcntl_exec('/usr/bin/true'),
    static function () {
        $pid = pcntl_fork();
        if ($pid === 0) exit(99);
        if ($pid > 0) pcntl_waitpid($pid, $status);
    },
] as $call) {
    try { $call('int'); }
    catch (SuhosinNg\Violation $e) { echo $e->ruleId, "\n"; }
}
PHP);
try {
    [$exit, $stdout, $stderr] = suhosinChild([$script], ['suhosin-ng.policy_file' => $policy, 'ffi.enable' => '1']);
    echo $stdout, 'exit=', $exit, ' events=', count(suhosinEvents($stderr)), "\n";
    if ($exit !== 0) echo $stderr;
} finally {
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
runtime_loading.ffi
runtime_loading.ffi
runtime_loading.ffi
process.default
process.default
exit=0 events=5
