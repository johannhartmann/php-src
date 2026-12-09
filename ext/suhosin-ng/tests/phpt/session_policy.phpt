--TEST--
suhosin-ng checks configured session settings, actual ID validation and alternative PHP APIs
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
if (!extension_loaded('session')) die('skip session not loaded');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';

$rules = [
    'save_handlers' => ['files'],
    'serializers' => ['php_serialize'],
    'strict_ids' => true,
    'cookie_secure' => true,
    'cookie_httponly' => true,
    'cookie_samesite' => 'Lax',
    'upload_progress' => false,
];
$eventsConfig = ['events' => ['max_per_request' => 32]];
$files = suhosinPolicy(['session' => $rules, 'ini' => ['fixed' => ['session.use_only_cookies' => '1']]] + $eventsConfig);
$users = suhosinPolicy(['session' => ['save_handlers' => ['files', 'user']] + $rules] + $eventsConfig);
$ordered = suhosinPolicy(['session' => ['serializers' => ['php_serialize', 'php']] + $rules]);
$reordered = suhosinPolicy(['session' => ['serializers' => ['PHP', 'PHP_SERIALIZE']] + array_reverse($rules)]);
$invalid = suhosinPolicy(['session' => ['save_handlers' => ['FILES', 'files']] + $rules]);
$directory = tempnam(sys_get_temp_dir(), 'suhosin-session');
unlink($directory);
mkdir($directory);
$settings = [
    'session.save_path' => $directory,
    'session.serialize_handler' => 'php_serialize',
    'session.use_strict_mode' => '1',
    'session.use_only_cookies' => '1',
    'session.cookie_secure' => '1',
    'session.cookie_httponly' => '1',
    'session.cookie_samesite' => 'Lax',
    'session.upload_progress.enabled' => '0',
    'session.cache_limiter' => '',
    'session.gc_probability' => '0',
];
$script = suhosinScript(<<<'PHP'
error_reporting(E_ALL & ~E_DEPRECATED);
set_error_handler(static fn($level, $message) => str_contains($message, 'is missing the validateId() method'), E_WARNING);
final class WithoutValidator implements SessionHandlerInterface, SessionIdInterface {
    public function open(string $path, string $name): bool { return true; }
    public function close(): bool { return true; }
    public function read(string $id): string { return 'a:0:{}'; }
    public function write(string $id, string $data): bool { return true; }
    public function destroy(string $id): bool { return true; }
    public function gc(int $max_lifetime): int|false { return 0; }
    public function create_sid(): string { return 'unvalidated'; }
}
final class DoesNotOpenParent extends SessionHandler {
    public function open(string $path, string $name): bool { return true; }
}
final class VerifiedHandler implements SessionHandlerInterface, SessionIdInterface, SessionUpdateTimestampHandlerInterface {
    public function open(string $path, string $name): bool { $GLOBALS['handled'][] = 'open'; return true; }
    public function close(): bool { $GLOBALS['handled'][] = 'close'; return true; }
    public function read(string $id): string { $GLOBALS['handled'][] = "read:$id"; return 'a:0:{}'; }
    public function write(string $id, string $data): bool { $GLOBALS['handled'][] = "write:$id"; return true; }
    public function destroy(string $id): bool { return true; }
    public function gc(int $max_lifetime): int|false { return 0; }
    public function create_sid(): string { return 'fresh'; }
    public function updateTimestamp(string $id, string $data): bool { return true; }
    public function validateId(string $id): bool { $GLOBALS['handled'][] = "validate:$id"; return $id === 'fresh'; }
}
function outcome(callable $fn): mixed {
    try { return $fn(); }
    catch (SuhosinNg\Violation $e) { return [$e->ruleId, $e->reason]; }
}
$result = [];
switch ($argv[1]) {
case 'files':
    foreach ([
        static fn() => ini_set('session.serialize_handler', 'php_binary'),
        static fn() => session_set_cookie_params(['Secure' => false]),
        static fn() => session_set_cookie_params(0, '/', '', null, false),
        static fn() => session_set_cookie_params(['SAMESITE' => 'Strict']),
        static fn() => session_set_save_handler(new SessionHandler, false),
        static fn() => session_start(['use_strict_mode' => false, 'use_only_cookies' => false]),
    ] as $call) {
        $result[] = outcome($call);
    }
    $result[] = [session_status(), ini_get('session.serialize_handler'), ini_get('session.save_handler'),
        ini_get('session.cookie_secure'), ini_get('session.cookie_httponly'), ini_get('session.cookie_samesite')];
    if (session_status() === PHP_SESSION_ACTIVE) session_abort();
    break;
case 'users':
    $handled = [];
    session_id('unrecognized');
    $result[] = outcome(static fn() => session_set_save_handler(new WithoutValidator, false));
    $result[] = ini_get('session.save_handler');
    $result[] = outcome(static fn() => session_set_save_handler(new VerifiedHandler, false));
    $result[] = [session_start(['cookie_samesite' => 'lAx']), session_id()];
    $_SESSION['value'] = 1;
    session_write_close();
    $result[] = $handled;
    break;
case 'files-ok':
    session_id('unrecognized');
    $result[] = [session_start(['serialize_handler' => 'PHP_SERIALIZE', 'cookie_samesite' => 'lAx']),
        session_id() !== 'unrecognized'];
    $_SESSION['n'] = 1;
    $result[] = session_write_close();
    $result[] = file_get_contents(session_save_path() . '/sess_' . session_id());
    break;
case 'validation-paths':
    $result[] = outcome(static fn() => session_set_save_handler(new DoesNotOpenParent, false));
    $result[] = outcome(static fn() => session_set_save_handler(new SessionHandler, false));
    session_id('unrecognized');
    $result[] = [session_start(), session_id() !== 'unrecognized'];
    session_abort();
    $handler = new VerifiedHandler;
    $handled = [];
    $result[] = outcome(static fn() => session_set_save_handler($handler->open(...), $handler->close(...),
        $handler->read(...), $handler->write(...), $handler->destroy(...), $handler->gc(...), $handler->create_sid(...)));
    $result[] = outcome(static fn() => session_set_save_handler($handler->open(...), $handler->close(...),
        $handler->read(...), $handler->write(...), $handler->destroy(...), $handler->gc(...), $handler->create_sid(...),
        $handler->validateId(...), $handler->updateTimestamp(...)));
    session_id('unrecognized');
    $result[] = [session_start(), session_id()];
    session_abort();
    $result[] = $handled;
    break;
}
echo json_encode($result, JSON_THROW_ON_ERROR), "\n";
PHP);

try {
    foreach (['enforce', 'observe'] as $mode) {
        foreach (['files' => $files, 'users' => $users, 'files-ok' => $files] as $case => $policy) {
            [$exit, $stdout, $stderr] = suhosinChild([$script, $case], $settings + [
                'suhosin-ng.policy_file' => $policy, 'suhosin-ng.mode' => $mode,
            ]);
            $events = suhosinEvents($stderr);
            echo $stdout, 'exit=', $exit, ' events=', json_encode(array_column($events, 'decision')), "\n";
            if ($exit || count($events) !== count(array_filter(explode("\n", $stderr)))) {
                echo $stderr;
            }
        }
    }
    [$exit, $stdout, $stderr] = suhosinChild([$script, 'validation-paths'], $settings + [
        'suhosin-ng.policy_file' => $users,
    ]);
    $events = suhosinEvents($stderr);
    echo $stdout, 'exit=', $exit, ' events=', json_encode(array_column($events, 'decision')), "\n";
    if ($exit || count($events) !== count(array_filter(explode("\n", $stderr)))) {
        echo $stderr;
    }
    foreach ([
        ['session.serialize_handler', 'php'],
        ['session.save_handler', 'missing'],
        ['session.cookie_secure', '0'],
        ['session.cookie_httponly', '0'],
        ['session.cookie_samesite', 'None'],
        ['session.use_strict_mode', '0'],
        ['session.upload_progress.enabled', '1'],
    ] as [$name, $value]) {
        [$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], [$name => $value] + $settings + [
            'suhosin-ng.policy_file' => $files, 'suhosin-ng.mode' => 'observe',
        ]);
        if ($exit === 0 || !str_contains($stderr, $name)) {
            echo "unexpected startup for $name\n$stdout$stderr";
        }
    }
    [$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], $settings + ['suhosin-ng.policy_file' => $invalid]);
    var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, 'nonempty array of unique names'));
    $fingerprints = [];
    foreach ([$ordered, $reordered] as $policy) {
        [$exit, $stdout, $stderr] = suhosinChild(['--ri', 'suhosin-ng'], $settings + ['suhosin-ng.policy_file' => $policy]);
        if ($exit !== 0) echo $stderr;
        preg_match('/Policy fingerprint => ([0-9a-f]{64})/', $stdout, $matches);
        $fingerprints[] = $matches[1] ?? null;
    }
    var_dump($fingerprints[0] !== null && $fingerprints[0] === $fingerprints[1]);
} finally {
    foreach (glob($directory . '/*') as $file) unlink($file);
    rmdir($directory);
    foreach ([$files, $users, $ordered, $reordered, $invalid, $script] as $file) unlink($file);
}
?>
--EXPECT--
[["session.serializers","serializer_denied"],["session.cookie_secure","session_setting_mismatch"],["session.cookie_httponly","session_setting_mismatch"],["session.cookie_samesite","session_setting_mismatch"],["session.save_handlers","save_handler_denied"],["ini.fixed","fixed_ini_value"],[1,"php_serialize","files","1","1","Lax"]]
exit=0 events=["deny","deny","deny","deny","deny","deny"]
[["session.strict_ids","session_validator_unavailable"],"files",true,[true,"fresh"],["open","validate:unrecognized","read:fresh","write:fresh","close"]]
exit=0 events=["deny"]
[[true,true],true,"a:1:{s:1:\"n\";i:1;}"]
exit=0 events=[]
["php_serialize",true,true,true,true,true,[2,"php_binary","user","0","0","Strict"]]
exit=0 events=["would_deny","would_deny","would_deny","would_deny","would_deny","would_deny","would_deny","would_deny"]
[true,"user",true,[true,"fresh"],["open","validate:unrecognized","read:fresh","write:fresh","close"]]
exit=0 events=["would_deny"]
[[true,true],true,"a:1:{s:1:\"n\";i:1;}"]
exit=0 events=[]
[["session.strict_ids","session_validator_unavailable"],true,[true,true],["session.strict_ids","session_validator_unavailable"],true,[true,"fresh"],["open","validate:unrecognized","read:fresh","close"]]
exit=0 events=["deny","deny"]
bool(true)
bool(true)
