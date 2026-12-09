<?php

function p1_entry($value, $unused = null) {
    echo "entry $value\n";
    return true;
}

function p1_unrelated() {
    return ord('A');
}

class P1FixtureBase {
    public function checked($value) {
        echo "base $value\n";
    }

    public function __call($method, $args) {
        echo "magic $method\n";
    }
}

class P1FixtureInherited extends P1FixtureBase {}

class P1FixtureOverride extends P1FixtureBase {
    public function checked($value) {
        echo "override $value\n";
    }
}

function denied($label, Closure $call) {
    try {
        $call();
        echo "unexpected success: $label\n";
    } catch (Throwable $e) {
        echo "$label: ", $e::class, ' ', $e->getMessage(), "\n";
    }
}

denied('direct', static fn() => p1_entry('blocked'));
denied('named', static fn() => p1_entry(unused: new stdClass, value: 'blocked'));
$function = 'p1_entry';
denied('dynamic', static fn() => $function(...['blocked']));
$closure = p1_entry(...);
denied('first-class', static fn() => $closure('blocked'));
denied('reflection', static fn() => (new ReflectionFunction('p1_entry'))->invoke('blocked'));
denied('native callback', static fn() => array_filter(['blocked'], $closure));
denied('fiber', static fn() => (new Fiber($closure))->start('blocked'));
denied('special opcode', static fn() => strlen('blocked'));
denied('constant fold', static fn() => strtolower('blocked'));
denied('frameless candidate', static fn() => array_key_exists('blocked', ['blocked' => 42]));
denied('nested builtin rewrite', static fn() => call_user_func_array('strlen', array_slice(['permitted'], 0, 1)));
denied('constant declaration', static function () { define('P1_BLOCKED_CONSTANT', 42); });
var_dump(defined('P1_BLOCKED_CONSTANT'));
denied('inherited implementation', static fn() => (new P1FixtureInherited)->checked('blocked'));
denied('magic implementation', static fn() => (new P1FixtureBase)->blocked());
(new P1FixtureOverride)->checked('blocked');
var_dump(strlen('permit'));
p1_entry('permit');
var_dump(p1_unrelated());

function p1_generator($scenario) {
    try {
        echo "generator entered\n";
        yield 1;
        echo "generator resumed\n";
    } finally {
        echo "generator finally\n";
    }
}

$generator = p1_generator('deny-start');
echo "generator created\n";
denied('generator start', static fn() => $generator->current());
$generator = p1_generator('deny-resume');
var_dump($generator->current());
denied('generator resume', static fn() => $generator->next());

$generator = p1_generator('deny-resume');
var_dump($generator->current());
denied('generator send', static fn() => $generator->send(7));
$generator = p1_generator('deny-start');
denied('generator fiber', static fn() => (new Fiber(static fn() => $generator->current()))->start());

function delegated() {
    try {
        yield from p1_generator('deny-start');
    } catch (Throwable $e) {
        echo 'delegated: ', $e::class, ' ', $e->getMessage(), "\n";
    }
}
delegated()->current();

$generator = p1_generator('deny-close');
var_dump($generator->current());
denied('generator close', static function () use (&$generator) { $generator = null; });

$generator = p1_generator('permit');
var_dump($generator->current());
denied('generator throw', static fn() => $generator->throw(new Exception('caller exception')));
