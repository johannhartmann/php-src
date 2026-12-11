--TEST--
suhosin-ng engine resource policy denies operations before side effects
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'profile' => 'engine',
    'code' => ['dynamic_strings' => 'allow'],
    'resources' => [
        'filesystem_read' => 'deny',
        'filesystem_write' => 'deny',
        'network_connect' => 'deny',
        'network_listen' => 'deny',
        'process_exec' => 'deny',
        'environment_read' => 'deny',
        'environment_write' => 'deny',
    ],
    'events' => ['max_per_request' => 32],
]);
$target = tempnam(sys_get_temp_dir(), 'suhosin-resource');
file_put_contents($target, 'original');
$marker = $target . '.process';
$script = suhosinScript(<<<'PHP'
$target = $argv[1];
$marker = $argv[2];
var_dump(file_get_contents(__FILE__));
var_dump(file_put_contents($target, 'changed'));
var_dump(@stream_socket_client('tcp://127.0.0.1:1', $errno, $error, 0.01));
var_dump(@stream_socket_server('tcp://127.0.0.1:0', $errno, $error));
var_dump(shell_exec('printf process > ' . escapeshellarg($marker)));
var_dump(getenv('PATH'));
var_dump(putenv('SUHOSIN_RESOURCE_TEST=changed'));
PHP);
try {
    [$exit, $stdout, $stderr] = suhosinChild([$script, $target, $marker], [
        'suhosin-ng.policy_file' => $policy,
        'suhosin-ng.mode' => 'enforce',
    ]);
    echo $stdout;
    var_dump($exit, file_get_contents($target), file_exists($marker));
    echo implode(',', array_column(suhosinEvents($stderr), 'operation')), "\n";
} finally {
    unlink($script);
    unlink($policy);
    unlink($target);
    @unlink($marker);
}
?>
--EXPECT--
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
int(0)
string(8) "original"
bool(false)
filesystem_read,filesystem_write,network_connect,network_listen,process_exec,environment_read,environment_write
