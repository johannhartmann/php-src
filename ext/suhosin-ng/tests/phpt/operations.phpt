--TEST--
suhosin-ng observes original wrapper registration and public unserialize behavior or denies them before side effects
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'runtime_loading' => ['user_stream_wrappers' => 'deny', 'dl' => 'deny'],
    'unserialize' => ['public_call' => 'deny'],
]);
$script = suhosinScript(<<<'PHP'
class Wrapper {}
class Fixture {
    public function __wakeup() { echo "wakeup\n"; }
}
foreach ([
    static fn() => stream_register_wrapper('testwrap', Wrapper::class),
    static fn() => stream_wrapper_unregister('file'),
    static fn() => stream_wrapper_restore('file'),
    static fn() => unserialize(serialize(new Fixture())),
] as $op) {
    try { $op(); }
    catch (SuhosinNg\Violation $e) { echo $e->ruleId, "\n"; }
}
echo in_array('testwrap', stream_get_wrappers(), true) ? "registered\n" : "not registered\n";
if ($argv[1] === 'enforce' && function_exists('dl')) {
    $fiber = new Fiber(static function () {
        try { dl('suhosin-test-nonexistent.so'); }
        catch (SuhosinNg\Violation $e) { echo $e->ruleId, "\n"; }
    });
    $fiber->start();
}
PHP);
try {
    foreach (['enforce', 'observe'] as $mode) {
        [$exit, $stdout, $stderr] = suhosinChild([$script, $mode], [
            'suhosin-ng.policy_file' => $policy,
            'suhosin-ng.mode' => $mode,
        ]);
        if ($mode === 'observe') {
            $plain = suhosinChild([$script, $mode], load: false);
            var_dump([$exit, $stdout] === array_slice($plain, 0, 2));
        }
        echo $stdout, 'exit=', $exit, ' ', implode(' ', array_column(suhosinEvents($stderr), 'decision')), "\n";
        if ($exit !== 0) echo $stderr;
    }
} finally {
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
runtime_loading.user_stream_wrappers
runtime_loading.user_stream_wrappers
runtime_loading.user_stream_wrappers
unserialize.public_call
not registered
runtime_loading.dl
exit=0 deny deny deny deny deny
bool(true)
wakeup
registered
exit=0 would_deny would_deny would_deny would_deny
