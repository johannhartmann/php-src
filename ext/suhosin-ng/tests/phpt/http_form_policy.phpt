--TEST--
suhosin-ng HTTP form policy is strict, stable, and requires the P3 Core API
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';

function launchHttpPolicy(array $config): array {
    $policy = suhosinPolicy($config);
    try {
        return suhosinChild(['--ri', 'suhosin-ng'], [
            'suhosin-ng.policy_file' => $policy,
            'session.upload_progress.enabled' => '0',
        ]);
    } finally {
        unlink($policy);
    }
}

$http = ['get' => ['fields' => 0, 'depth' => null], 'query_raw_bytes' => 64];
$base = ['profile' => 'engine'];
foreach ([
    [$base + ['http_input' => ['get' => ['fields' => -1]]], 'invalid or unsupported http_input field limits'],
    [$base + ['http_input' => ['query_raw_bytes' => '64']], 'raw limits must be nonnegative integers or null'],
    [$base + ['http_input' => ['duplicate_scalar_paths' => true]], 'duplicate and collision actions must be allow or deny'],
    [$base + ['http_input' => ['unknown' => 0]], 'unknown or unsupported http_input fields'],
    [$base + ['http_input' => ['multipart' => ['file_bytes' => -1]]], 'invalid or unsupported http_input multipart limits'],
    [['http_input' => $http], 'parser budgets require the engine profile'],
] as [$config, $message]) {
    [$exit, $stdout, $stderr] = launchHttpPolicy($config);
    var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, $message));
}

[$exit, $stdout] = launchHttpPolicy(['http_input' => ['get' => ['fields' => 0]]]);
var_dump($exit === 0 && str_contains($stdout, 'SAPI HTTP field adapter => enforced'));
[$exit, $stdout, $stderr] = launchHttpPolicy($base + ['http_input' => $http]);
if (getenv('SUHOSIN_NG_TEST_P3') === '1') {
    var_dump($exit === 0 && str_contains($stdout, 'P3 HTTP form budgets => enforced'));
    [$exit, $reordered] = launchHttpPolicy($base + ['http_input' => [
        'query_raw_bytes' => 64, 'get' => ['depth' => null, 'fields' => 0],
    ]]);
    preg_match('/Policy fingerprint => ([0-9a-f]{64})/', $stdout, $old);
    preg_match('/Policy fingerprint => ([0-9a-f]{64})/', $reordered, $new);
    var_dump($exit === 0 && isset($old[1], $new[1]) && $old[1] === $new[1]);
} else {
    var_dump($exit !== 0 && $stdout === '' && (str_contains($stderr, 'P3 form API') || str_contains($stderr, 'P1 and P2 APIs')));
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
bool(true)
bool(true)
bool(true)
