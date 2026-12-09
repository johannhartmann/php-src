--TEST--
suhosin-ng pins native memory and execution limits and mediates set_time_limit
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';

$fixed = [
    'memory_limit' => '96M',
    'max_memory_limit' => '128M',
    'memory_hard_limit_percent' => '155',
    'max_execution_time' => '15',
];
$policy = suhosinPolicy(['ini' => ['fixed' => $fixed]]);
$bad = suhosinPolicy(['ini' => ['fixed' => ['memory_limit' => '256M'] + $fixed]]);
$invalid = suhosinPolicy(['ini' => ['fixed' => ['max_execution_time' => '1K']]]);
$entry = suhosinScript(<<<'PHP'
$outcomes = [];
foreach ([
    static fn() => ini_set('memory_limit', '100663296'),
    static fn() => ini_set('memory_limit', '112M'),
    static fn() => ini_set('memory_hard_limit_percent', '200'),
    static fn() => set_time_limit(0),
] as $set) {
    try { $outcomes[] = $set(); }
    catch (SuhosinNg\Violation $e) { $outcomes[] = [$e->ruleId, $e->reason]; }
}
echo json_encode([$outcomes, ini_get('memory_limit'), ini_get('memory_hard_limit_percent'), ini_get('max_execution_time')]), "\n";
PHP);
try {
    foreach (['enforce', 'observe'] as $mode) {
        [$exit, $stdout, $stderr] = suhosinChild([$entry], $fixed + [
            'suhosin-ng.policy_file' => $policy, 'suhosin-ng.mode' => $mode,
        ]);
        echo $stdout, 'exit=', $exit, ' operations=', json_encode(array_column(suhosinEvents($stderr), 'operation')), "\n";
        if ($exit) echo $stderr;
    }
    foreach ([$bad => 'fixed memory_limit exceeds', $invalid => 'invalid fixed memory'] as $candidate => $message) {
        [$exit, $stdout, $stderr] = suhosinChild([$entry], $fixed + ['suhosin-ng.policy_file' => $candidate]);
        var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, $message));
    }
    [$exit, $stdout, $stderr] = suhosinChild([$entry], ['max_execution_time' => '0'] + $fixed + [
        'suhosin-ng.policy_file' => $policy, 'suhosin-ng.mode' => 'observe',
    ]);
    var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, 'mismatched startup condition: max_execution_time'));
} finally {
    foreach ([$policy, $bad, $invalid, $entry] as $file) unlink($file);
}
?>
--EXPECT--
[["96M",["ini.fixed","fixed_ini_value"],["ini.fixed","fixed_ini_value"],["ini.fixed","fixed_ini_value"]],"100663296","155","15"]
exit=0 operations=["memory_limit","memory_hard_limit_percent","max_execution_time"]
[["96M","100663296","155",true],"112M","200","0"]
exit=0 operations=["memory_limit","memory_hard_limit_percent","max_execution_time"]
bool(true)
bool(true)
bool(true)
