--TEST--
suhosin-ng permits exact structured process calls and blocks shell and descriptor side effects
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (!is_executable('/usr/bin/env') || !is_executable('/usr/bin/touch')) die('skip needs env and touch');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$descriptors = [['pipe', 'r'], ['pipe', 'w'], ['pipe', 'w']];
$policy = suhosinPolicy(['process' => ['default' => 'deny', 'allow' => [[
    'program' => realpath('/usr/bin/env'),
    'args' => [],
    'cwd' => '/',
    'env' => ['SUHOSIN_FIXTURE' => 'yes'],
    'descriptors' => $descriptors,
]]]]);
$script = suhosinScript(<<<'PHP'
$descriptors = [['pipe', 'r'], ['pipe', 'w'], ['pipe', 'w']];
$env = ['SUHOSIN_FIXTURE' => 'yes'];
$program = realpath('/usr/bin/env');
$command = '/usr/bin/touch ' . escapeshellarg($argv[1]);
$run = static function (string $label, Closure $op) {
    try { $op(); }
    catch (SuhosinNg\Violation $e) { echo "$label $e->reason\n"; }
};
$run('direct', static fn() => shell_exec($command));
$run('backticks', static fn() => `$command`);
$run('callable', static fn() => (exec(...))($command));
$run('reflection', static fn() => (new ReflectionFunction('popen'))->invoke($command, 'r'));
$run('argv', static fn() => proc_open(['/usr/bin/touch', $argv[1]], $descriptors, $pipes, '/', $env));
$run('fd', static fn() => proc_open([$program], [['file', $argv[1], 'w'], $descriptors[1], $descriptors[2]], $pipes, '/', $env));
$run('environment', static fn() => proc_open([$program], $descriptors, $pipes, '/', null));
$run('cwd', static fn() => proc_open([$program], $descriptors, $pipes, '/tmp', $env));
$proc = proc_open(command: [$program], descriptor_spec: $descriptors, pipes: $pipes, cwd: '/', env_vars: $env);
fclose($pipes[0]);
echo stream_get_contents($pipes[1]);
fclose($pipes[1]);
fclose($pipes[2]);
echo 'child exit=', proc_close($proc), "\n";
var_dump(file_exists($argv[1]));
PHP);
$marker = tempnam(sys_get_temp_dir(), 'suhosin-marker');
unlink($marker);
try {
    [$exit, $stdout, $stderr] = suhosinChild([$script, $marker], [
        'suhosin-ng.policy_file' => $policy,
        'error_reporting' => E_ALL & ~E_DEPRECATED,
        'opcache.enable_cli' => 1,
        'opcache.jit' => 'function',
        'opcache.jit_buffer_size' => '16M',
        'opcache.file_update_protection' => 0,
    ]);
    echo $stdout, 'exit=', $exit, ' events=', count(suhosinEvents($stderr)), "\n";
    if ($exit !== 0) echo $stderr;
} finally {
    if (file_exists($marker)) unlink($marker);
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
direct shell_command_denied
backticks shell_command_denied
callable shell_command_denied
reflection shell_command_denied
argv process_not_allowed
fd descriptors_not_allowed
environment context_unavailable
cwd process_not_allowed
SUHOSIN_FIXTURE=yes
child exit=0
bool(false)
exit=0 events=5
