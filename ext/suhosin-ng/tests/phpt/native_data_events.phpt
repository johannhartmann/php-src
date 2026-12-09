--TEST--
suhosin-ng reports native parser measurements without logging serialized content
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (getenv('SUHOSIN_NG_TEST_MEASURED') !== '1') die('skip patched PHP with event measurements required');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$script = suhosinScript(<<<'PHP'
try { unserialize('a:1:{i:0;i:1;}'); }
catch (SuhosinNg\Violation $error) { echo $error->reason, "\n"; }
PHP);
try {
    foreach (['input_bytes' => 13, 'depth' => 0, 'elements' => 2] as $domain => $limit) {
        $policy = suhosinPolicy([
            'profile' => 'engine',
            'unserialize' => [
                'public_call' => 'allow', 'input_bytes' => 128,
                'native_parser' => [$domain => $limit],
            ],
        ]);
        try {
            [$exit, $stdout, $stderr] = suhosinChild([$script], ['suhosin-ng.policy_file' => $policy]);
            echo $stdout;
            foreach (suhosinEvents($stderr) as $event) {
                echo json_encode([$event['limit'] ?? null, $event['observed'] ?? null]), "\n";
                var_dump($event['source'] === 'sha256:' . hash('sha256', realpath($script))
                    && !str_contains($stderr, $script) && !str_contains($stderr, 'a:1:{i:0;i:1;}'));
            }
            if ($exit) echo $stderr;
        } finally {
            unlink($policy);
        }
    }
} finally {
    unlink($script);
}
?>
--EXPECT--
data_bytes_exceeded
[13,14]
bool(true)
data_depth_exceeded
[0,1]
bool(true)
data_elements_exceeded
[2,3]
bool(true)
