<?php

function suhosinChild(array $args, array $ini = [], bool $load = true): array
{
    $cmd = [PHP_BINARY, '-n', '-d', 'display_errors=stderr', '-d', 'log_errors=0'];
    if ($load) {
        $cmd[] = '-d';
        $cmd[] = 'zend_extension=' . getenv('SUHOSIN_NG_TEST_EXTENSION');
        $ini += ['suhosin-ng.policy_file' => __DIR__ . '/deny.json'];
    }
    foreach ($ini as $name => $value) {
        $cmd[] = '-d';
        $cmd[] = "$name=$value";
    }
    $errors = tmpfile();
    $process = proc_open([...$cmd, ...$args], [1 => ['pipe', 'w'], 2 => $errors], $pipes);
    $stdout = stream_get_contents($pipes[1]);
    fclose($pipes[1]);
    $exit = proc_close($process);
    rewind($errors);
    $stderr = stream_get_contents($errors);
    fclose($errors);
    return [$exit, $stdout, $stderr];
}

function suhosinEvents(string $stderr): array
{
    return array_map(
        static fn($line) => json_decode($line, true, flags: JSON_THROW_ON_ERROR),
        array_filter(explode("\n", $stderr), static fn($line) => str_starts_with($line, '{')),
    );
}

function suhosinPolicy(array $domains): string
{
    $file = tempnam(sys_get_temp_dir(), 'suhosin-policy');
    $default = json_decode(file_get_contents(__DIR__ . '/deny.json'), true);
    file_put_contents($file, json_encode(array_replace($default, $domains), JSON_THROW_ON_ERROR));
    return $file;
}

function suhosinScript(string $script): string
{
    $file = tempnam(sys_get_temp_dir(), 'suhosin-script');
    file_put_contents($file, "<?php\n" . $script);
    return $file;
}
