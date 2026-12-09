--TEST--
suhosin-ng protects fixed session INI through direct and session_start changes before a session opens
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (!extension_loaded('session')) die('skip session not loaded');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy(['ini' => ['fixed' => [
    'allow_url_include' => '0',
    'session.use_only_cookies' => '1',
]]]);
$directory = tempnam(sys_get_temp_dir(), 'suhosin-session');
unlink($directory);
mkdir($directory);
$script = suhosinScript(<<<'PHP'
$result = [];
try { $result[] = ini_set('session.use_only_cookies', '0'); }
catch (SuhosinNg\Violation $e) { $result[] = $e->ruleId; }
$result[] = ini_get('session.use_only_cookies');
ini_restore('session.use_only_cookies');
session_id('fixture');
try { $result[] = session_start(['use_only_cookies' => false]); }
catch (SuhosinNg\Violation $e) { $result[] = $e->ruleId; }
$result[] = session_status();
if (session_status() === PHP_SESSION_ACTIVE) {
    $_SESSION['fixture'] = true;
    session_write_close();
}
$result[] = file_exists(ini_get('session.save_path') . '/sess_' . session_id());
echo json_encode($result), "\n";
PHP);
try {
    $ini = ['suhosin-ng.policy_file' => $policy, 'session.save_path' => $directory];
    foreach (['enforce', 'observe'] as $mode) {
        [$exit, $stdout, $stderr] = suhosinChild([$script], $ini + ['suhosin-ng.mode' => $mode]);
        echo $stdout, 'exit=', $exit, ' events=', count(suhosinEvents($stderr)), "\n";
        if ($exit !== 0) echo $stderr;
    }
    [$exit, $stdout, $stderr] = suhosinChild([$script], $ini + [
        'session.use_only_cookies' => '0',
        'suhosin-ng.mode' => 'observe',
    ]);
    var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, 'mismatched startup condition: session.use_only_cookies'));
} finally {
    foreach (glob($directory . '/*') as $file) unlink($file);
    rmdir($directory);
    unlink($script);
    unlink($policy);
}
?>
--EXPECT--
["ini.fixed","1","ini.fixed",1,false]
exit=0 events=2
["1","0",true,2,true]
exit=0 events=2
bool(true)
