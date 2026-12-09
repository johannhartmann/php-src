--TEST--
suhosin-ng enforces an opt-in P1 depth limit across direct calls, Fibers and generator resumption
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (getenv('SUHOSIN_NG_TEST_PATCHED') !== '1') die('skip patched PHP required');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';

$rules = ['default' => 'allow', 'deny' => [], 'max_depth' => 4];
$policy = suhosinPolicy(['profile' => 'engine', 'functions' => $rules]);
$stock = suhosinPolicy(['profile' => 'extension', 'functions' => $rules]);
$invalid = suhosinPolicy(['profile' => 'engine', 'functions' => ['max_depth' => 0] + $rules]);
$entry = suhosinScript(<<<'PHP'
function descend(int $n): int {
    if (!$n) return 0;
    return 1 + descend($n - 1);
}
function foldCandidate(int $n): int {
    return $n ? foldCandidate($n - 1) : strlen('known');
}
function leafValue(int $n): int {
    return $n;
}
function callbackDepth(int $n): int {
    return $n ? callbackDepth($n - 1) : array_map('leafValue', [7])[0];
}
function startDeep(Fiber $fiber, int $n): mixed {
    return $n ? startDeep($fiber, $n - 1) : $fiber->start();
}
function generatorValue(): Generator {
    yield 'first';
    $GLOBALS['resumed'] = true;
    yield 'second';
}
function resumeDeep(Generator $generator, int $n): void {
    if ($n) resumeDeep($generator, $n - 1);
    else $generator->next();
}
function delegatedLeaf(): Generator {
    yield descend(2);
}
function delegating(): Generator {
    yield from delegatedLeaf();
}
function closing(): Generator {
    try { yield 'open'; }
    finally { $GLOBALS['closed'] = true; }
}
function closeDeep(?Generator &$generator, int $n): void {
    if ($n) closeDeep($generator, $n - 1);
    else $generator = null;
}
for ($i = 0; $i < 300; $i++) descend(3);
$limit = descend(3);
try { $direct = descend(4); }
catch (SuhosinNg\Violation $e) { $direct = $e->ruleId; }
try { $builtin = foldCandidate(3); }
catch (SuhosinNg\Violation $e) { $builtin = $e->ruleId; }
try { $callback = callbackDepth(2); }
catch (SuhosinNg\Violation $e) { $callback = $e->ruleId; }
$fiber = new Fiber(static function () {
    Fiber::suspend(descend(2));
    return descend(2);
});
$first = startDeep($fiber, 2);
$outside = descend(3);
$fiber->resume();
$last = $fiber->getReturn();
$resumed = false;
$generator = generatorValue();
$generator->current();
try { resumeDeep($generator, 2); $resume = 'allowed'; }
catch (SuhosinNg\Violation $e) { $resume = $e->reason; }
$delegated = null;
foreach (delegating() as $item) $delegated = $item;
$closed = false;
$toClose = closing();
$toClose->current();
try { closeDeep($toClose, 3); $close = 'allowed'; }
catch (SuhosinNg\Violation $e) { $close = $e->reason; }
echo json_encode([$limit, $direct, $builtin, $callback, $first, $outside, $last, $resumed, $resume,
    $delegated, $closed, $close]), "\n";
PHP);
$jit = getenv('SUHOSIN_NG_TEST_DEPTH_JIT');
$ini = [];
$driver = null;
if ($jit === 'function' || $jit === 'tracing') {
    $ini = [
        'opcache.enable_cli' => '1', 'opcache.jit' => $jit, 'opcache.jit_buffer_size' => '16M',
        'opcache.file_update_protection' => '0', 'suhosin-ng.require_jit' => '1',
    ];
    $driver = suhosinScript('$before = opcache_get_status(false)["jit"];' .
        'require ' . var_export($entry, true) . ';' .
        '$after = opcache_get_status(false)["jit"];' .
        'if (!$after["on"] || $after["buffer_free"] >= $before["buffer_free"]) exit(89);');
}
try {
    foreach (['enforce', 'observe'] as $mode) {
        [$exit, $stdout, $stderr] = suhosinChild([$driver ?? $entry], $ini + [
            'suhosin-ng.mode' => $mode, 'suhosin-ng.policy_file' => $policy,
        ]);
        $events = suhosinEvents($stderr);
        echo $stdout, 'exit=', $exit, ' operations=', json_encode(array_column($events, 'operation')), "\n";
        $first = reset($events);
        var_dump($first['limit'] === 4 && $first['observed'] === 5
            && $first['source'] === 'sha256:' . hash('sha256', realpath($entry)));
        if ($exit) echo $stderr;
    }
    foreach ([$stock => 'functions rules require profile engine', $invalid => 'must be a positive integer']
        as $file => $message) {
        [$exit, $stdout, $stderr] = suhosinChild([$entry], ['suhosin-ng.policy_file' => $file]);
        var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, $message));
    }
} finally {
    foreach ([$policy, $stock, $invalid, $entry] as $file) unlink($file);
    if ($driver !== null) unlink($driver);
}
?>
--EXPECT--
[3,"functions.max_depth","functions.max_depth","functions.max_depth",2,3,2,false,"call_depth_exceeded",2,false,"call_depth_exceeded"]
exit=0 operations=["function_call","function_call","function_call","generator_resume","generator_close"]
bool(true)
[3,4,5,7,2,3,2,true,"allowed",2,true,"allowed"]
exit=0 operations=["function_call","function_call","function_call","generator_resume","generator_close"]
bool(true)
bool(true)
bool(true)
