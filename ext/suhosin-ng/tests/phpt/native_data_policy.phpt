--TEST--
suhosin-ng native deserialization policy validates input and requires the P4 Core API
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';

function nativeDataInfo(string $profile, array $parser): array {
    $policy = suhosinPolicy([
        'profile' => $profile,
        'unserialize' => ['public_call' => 'deny', 'native_parser' => $parser],
    ]);
    try {
        return suhosinChild(['--ri', 'suhosin-ng'], ['suhosin-ng.policy_file' => $policy]);
    } finally {
        unlink($policy);
    }
}

foreach ([
    ['extension', ['depth' => 0], 'native_parser requires the engine profile'],
    ['engine', ['depth' => -1], 'invalid unserialize.native_parser limits'],
    ['engine', ['object_values' => false], 'object_values must be allow or deny'],
    ['engine', ['unknown' => 1], 'unsupported unserialize.native_parser fields'],
] as [$profile, $limits, $message]) {
    [$exit, $stdout, $stderr] = nativeDataInfo($profile, $limits);
    var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, $message));
}

[$exit, $stdout, $stderr] = nativeDataInfo('engine', ['object_values' => 'deny', 'input_bytes' => null, 'elements' => 1]);
if (getenv('SUHOSIN_NG_TEST_P4') === '1') {
    var_dump($exit === 0 && str_contains($stdout, 'P4 native data reads => enforced')
        && str_contains($stdout, 'P4 session commits => enforced'));
    [$exit, $reordered] = nativeDataInfo('engine', ['elements' => 1, 'object_values' => 'deny', 'input_bytes' => null]);
    preg_match('/Policy fingerprint => ([0-9a-f]{64})/', $stdout, $first);
    preg_match('/Policy fingerprint => ([0-9a-f]{64})/', $reordered, $second);
    var_dump($exit === 0 && isset($first[1], $second[1]) && $first[1] === $second[1]);
} else {
    var_dump($exit !== 0 && $stdout === '' && (str_contains($stderr, 'P4 data read and commit API')
        || str_contains($stderr, 'P1 and P2 APIs')));
    var_dump(true);
}
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
bool(true)
