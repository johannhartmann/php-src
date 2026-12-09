--TEST--
suhosin-ng engine requires the Core APIs and enforces selected implementations and argument predicates
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$policy = suhosinPolicy([
    'profile' => 'engine',
    'functions' => [
        'default' => 'allow',
        'deny' => [
            '\Fixture\blocked',
            'Fixture\Base::run',
            'Fixture\TraitGate::traitTarget',
            'Fixture\TraitAlias::selectedAlias',
            ['target' => 'Fixture\entry', 'argument' => 1, 'prefix' => 'internal-'],
        ],
    ],
    'events' => ['max_per_request' => 32],
]);
$fixture = suhosinScript(<<<'PHP'
namespace Fixture;
function blocked() { return "blocked body"; }
function entry($arg) { return is_string($arg) ? "allow-value" : "native-type"; }
class Base { public function run() { return "base"; } }
class Inherit extends Base {}
class Override extends Base { public function run() { return "override"; } }
trait TraitGate { public function traitTarget() { return "trait"; } }
class UseGate { use TraitGate { traitTarget as renamed; } }
trait TraitPlain { public function unmarked() { return "unmarked"; } }
class TraitAlias { use TraitPlain { unmarked as selectedAlias; } }
$actions = [
    static fn() => blocked(),
    static fn() => (new Inherit)->run(),
    static fn() => (new Override)->run(),
    static fn() => (new UseGate)->renamed(),
    static fn() => (new TraitAlias)->selectedAlias(),
    static fn() => (new TraitAlias)->unmarked(),
    static fn() => entry('public-data'),
    static fn() => (entry(...))('internal-data'),
    static fn() => entry([]),
];
$results = [];
foreach ($actions as $action) {
    try { $results[] = $action(); }
    catch (\SuhosinNg\Violation $e) { $results[] = $e->reason; }
}
echo json_encode($results), "\n";
PHP);
try {
    $ini = ['suhosin-ng.policy_file' => $policy];
    if (getenv('SUHOSIN_NG_TEST_PATCHED') !== '1') {
        [$exit, $stdout, $stderr] = suhosinChild([$fixture], $ini);
        var_dump($exit !== 0 && $stdout === '' && str_contains($stderr, 'engine profile requires the PHP 8.6.0 P1 and P2 APIs'));
        var_dump(true, true, true);
    } else {
        [$exit, $stdout, $stderr] = suhosinChild([$fixture], $ini + ['opcache.enable_cli' => '1']);
        var_dump($exit === 0 && json_decode($stdout, true) === [
            'function_denied', 'function_denied', 'override', 'function_denied', 'function_denied',
            'unmarked', 'allow-value', 'argument_prefix_denied', 'context_unavailable',
        ]);
        var_dump(array_column(suhosinEvents($stderr), 'profile') === array_fill(0, 6, 'engine'));
        [$exit, $stdout, $stderr] = suhosinChild([$fixture], $ini + ['suhosin-ng.mode' => 'observe']);
        var_dump($exit === 0 && json_decode($stdout, true) === [
            'blocked body', 'base', 'override', 'trait', 'unmarked',
            'unmarked', 'allow-value', 'allow-value', 'native-type',
        ] && array_column(suhosinEvents($stderr), 'decision') === array_fill(0, 6, 'would_deny'));
        [$exit, $stdout] = suhosinChild(['--ri', 'suhosin-ng'], $ini);
        var_dump($exit === 0 && str_contains($stdout, 'Profile => engine') && str_contains($stdout, 'P1 call mediation => enforced')
            && str_contains($stdout, 'P2 code admission => enforced'));
        if ($exit !== 0) echo $stdout, $stderr;
    }
} finally {
    unlink($policy);
    unlink($fixture);
}
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
bool(true)
