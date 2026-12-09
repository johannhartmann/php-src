--TEST--
suhosin-ng checks public unserialize bytes and effective call options without rewriting them
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'unserialize' => ['public_call' => 'allow', 'input_bytes' => 5, 'max_depth' => 2, 'allowed_classes' => false],
]);
$script = suhosinScript(<<<'PHP'
foreach ([
    ['i:4;', ['allowed_classes' => false, 'max_depth' => 2]],
    ['i:42;', ['allowed_classes' => false, 'max_depth' => 2]],
    ['i:420;', ['allowed_classes' => false, 'max_depth' => 2]],
    ['i:42;', ['allowed_classes' => true, 'max_depth' => 2]],
    ['i:42;', ['allowed_classes' => false, 'max_depth' => 0]],
    ['i:42;', ['allowed_classes' => false, 'max_depth' => 3]],
    ['i:42;', ['allowed_classes' => false]],
] as [$raw, $options]) {
    try { var_dump(unserialize(data: $raw, options: $options)); }
    catch (SuhosinNg\Violation $e) { echo $e->reason, "\n"; }
}
PHP);
try {
    [$exit, $stdout, $stderr] = suhosinChild([$script], ['suhosin-ng.policy_file' => $policy]);
    echo $stdout, 'exit=', $exit, "\n";
    foreach (suhosinEvents($stderr) as $event) {
        $source = 'sha256:' . hash('sha256', realpath($script));
        var_dump($event['source'] === $source && !str_contains($stderr, $script));
        echo json_encode([$event['limit'] ?? null, $event['observed'] ?? null]), "\n";
    }
    if ($exit !== 0) echo $stderr;
} finally {
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
int(4)
int(42)
input_bytes_exceeded
allowed_classes_required_false
max_depth_outside_policy
max_depth_outside_policy
max_depth_outside_policy
exit=0
bool(true)
[5,6]
bool(true)
[null,null]
bool(true)
[null,null]
bool(true)
[2,3]
bool(true)
[null,null]
