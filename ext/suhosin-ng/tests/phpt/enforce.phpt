--TEST--
suhosin-ng denies string compilation before parsing or running the code
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$file = tempnam(sys_get_temp_dir(), 'suhosin');
file_put_contents($file, <<<'PHP'
<?php
$counter = 0;
var_dump(ini_set('suhosin-ng.mode', 'observe'));
$invoke = function ($program) use (&$counter) {
    try {
        eval($program);
    } catch (Throwable $e) {
        echo $e::class, ' ', $e->ruleId, ' ', $e->reason, "\n";
    }
};
$invoke('$counter++;');
(new ReflectionFunction($invoke))->invoke('deliberately invalid php');
(new Fiber($invoke))->start('echo "secret fixture";');
$invoke('$counter++;');
$invoke('$counter++;');
$invoke('$counter++;');
register_shutdown_function($invoke, 'echo "not executed";');
echo "counter=$counter\n";
PHP);
try {
    [$exit, $output, $stderr] = suhosinChild([$file]);
    echo $output;
    $events = suhosinEvents($stderr);
    echo 'exit=', $exit, ' events=', count($events), "\n";
    $ids = array_unique(array_column($events, 'request_id'));
    var_dump(count($ids) === 1 && (bool) preg_match('/^[a-f0-9]{32}$/', reset($ids)));
    var_dump(count(array_unique(array_column($events, 'policy_fingerprint'))) === 1);
    var_dump(!str_contains($stderr, 'secret fixture'));
} finally {
    unlink($file);
}
?>
--EXPECT--
bool(false)
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
counter=0
SuhosinNg\Violation code.dynamic_strings dynamic_string_denied
exit=0 events=5
bool(true)
bool(true)
bool(true)
