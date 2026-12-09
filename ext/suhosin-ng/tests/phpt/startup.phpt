--TEST--
suhosin-ng fails startup for invalid or unsupported policies, even in observe mode
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$base = file_get_contents(__DIR__ . '/deny.json');
$cases = [
    'malformed' => [$base . ']', 'invalid policy JSON'],
    'escaped duplicate' => [str_replace('"deny"', '"deny", "dy\u006eamic_strings":"allow"', $base), 'invalid policy JSON'],
    'deep' => [str_repeat('[', 33) . '0' . str_repeat(']', 33), 'invalid policy JSON'],
    'too large' => [$base . str_repeat(' ', 1024 * 1024), 'at most 1 MiB'],
    'profile' => [str_replace('"extension"', '"unknown"', $base), 'profile must be extension or engine'],
    'incomplete code policy' => [str_replace('"deny"', '"deny","local_roots":[]', $base), 'code provenance requires'],
    'not a bool' => [str_replace('"max_per_request"', '"include_argument_values":0,"max_per_request"', $base), 'unsupported events'],
];
$path = tempnam(sys_get_temp_dir(), 'suhosin');
try {
    foreach ($cases as $name => [$contents, $diagnosis]) {
        file_put_contents($path, $contents);
        [$exit, $stdout, $stderr] = suhosinChild(['-r', 'echo "unexpected";'], [
            'suhosin-ng.policy_file' => $path,
            'suhosin-ng.mode' => 'observe',
        ]);
        echo "$name: ", $exit !== 0 && $stdout === '' && str_contains($stderr, $diagnosis) ? 'rejected' : 'failed', "\n";
    }
    file_put_contents($path, $base);
    [$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], ['suhosin-ng.policy_file' => $path]);
    var_dump($exit === 0 && str_contains($stdout, 'Active adapters => compile_string') && $stderr === '');
    preg_match('/Policy fingerprint => ([a-f0-9]{64})/', $stdout, $match);
    file_put_contents($path, json_encode(array_reverse(json_decode($base, true))));
    [, $reordered] = suhosinChild(['--ri', 'suhosin-ng'], ['suhosin-ng.policy_file' => $path]);
    var_dump(isset($match[1]) && str_contains($reordered, $match[1]));
} finally {
    unlink($path);
}
?>
--EXPECT--
malformed: rejected
escaped duplicate: rejected
deep: rejected
too large: rejected
profile: rejected
incomplete code policy: rejected
not a bool: rejected
bool(true)
bool(true)
