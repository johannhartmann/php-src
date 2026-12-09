--TEST--
suhosin-ng also covers native CLI string compilation and preserves behavior in observe
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$args = ['-r', 'echo eval("return 6 * 7;"), "\n";'];
$stock = suhosinChild($args, load: false);
$observe = suhosinChild($args, ['suhosin-ng.mode' => 'observe']);
var_dump(array_slice($observe, 0, 2) === array_slice($stock, 0, 2));
echo $observe[1];
echo implode(' ', array_column(suhosinEvents($observe[2]), 'decision')), "\n";
$enforce = suhosinChild($args);
var_dump($enforce[0] !== 0, $enforce[1] === '');
echo implode(' ', array_column(suhosinEvents($enforce[2]), 'decision')), "\n";
var_dump(str_contains($enforce[2], 'SuhosinNg\Violation'));
$path = tempnam(sys_get_temp_dir(), 'suhosin');
try {
    file_put_contents($path, str_replace('"deny"', '"allow"', file_get_contents(__DIR__ . '/deny.json')));
    var_dump(suhosinChild($args, ['suhosin-ng.policy_file' => $path]) === $stock);
} finally {
    unlink($path);
}
?>
--EXPECT--
bool(true)
42
would_deny would_deny
bool(true)
bool(true)
deny
bool(true)
bool(true)
