--TEST--
suhosin-ng charges actual decompression and archive extraction output
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (!extension_loaded('zlib') || !extension_loaded('bz2') || !extension_loaded('zip')) die('skip zlib, bz2 and zip required');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'profile' => 'engine',
    'code' => ['dynamic_strings' => 'allow'],
    'expansion' => ['decompression_bytes' => 100, 'archive_bytes' => 100, 'request_bytes' => 200],
    'events' => ['max_per_request' => 8],
]);
$script = suhosinScript(<<<'PHP'
if ($argv[1] === 'zlib') {
    $stream = fopen('php://temp', 'w+b');
    fwrite($stream, gzdeflate(str_repeat('z', 1000)));
    rewind($stream);
    stream_filter_append($stream, 'zlib.inflate', STREAM_FILTER_READ);
    var_dump(@stream_get_contents($stream));
} elseif ($argv[1] === 'bz2') {
    var_dump(@bzdecompress(bzcompress(str_repeat('b', 1000))));
} else {
    $base = $argv[2];
    mkdir($base);
    $zip = new ZipArchive();
    $zip->open($base . '/test.zip', ZipArchive::CREATE);
    $zip->addFromString('nested/file.txt', str_repeat('a', 1000));
    $zip->close();
    $zip->open($base . '/test.zip');
    var_dump(@$zip->extractTo($base . '/out'));
    var_dump(file_exists($base . '/out/nested/file.txt'));
    @unlink($base . '/out/nested/file.txt');
    @rmdir($base . '/out/nested');
    @rmdir($base . '/out');
    @unlink($base . '/test.zip');
    @rmdir($base);
}
PHP);
try {
    foreach (['zlib', 'bz2', 'zip'] as $mode) {
        $base = sys_get_temp_dir() . '/suhosin-expansion-' . bin2hex(random_bytes(6));
        [$exit, $stdout, $stderr] = suhosinChild([$script, $mode, $base], [
            'suhosin-ng.policy_file' => $policy,
            'suhosin-ng.mode' => 'enforce',
        ]);
        $event = suhosinEvents($stderr)[0];
        echo $mode, ':', $exit, ':', trim($stdout), ':', $event['rule_id'], ':', $event['limit'], ':',
            ($event['observed'] > $event['limit'] ? 'over' : 'within'), "\n";
    }
} finally {
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
zlib:0:string(0) "":expansion.decompression_bytes:100:over
bz2:0:int(-3):expansion.decompression_bytes:100:over
zip:0:bool(false)
bool(false):expansion.archive_bytes:100:over
