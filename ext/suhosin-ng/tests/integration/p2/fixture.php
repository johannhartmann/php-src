<?php

class P2FixtureWrapper {
    public $context;

    public function stream_open($path, $mode, $options, &$openedPath) {
        echo "wrapper was called\n";
        return false;
    }
}

function denied(Closure $operation): void {
    try {
        $operation();
        echo "enabled\n";
    } catch (Exception $error) {
        echo $error->getMessage(), "\n";
    }
}

stream_wrapper_register('p2fixture', P2FixtureWrapper::class);
denied(static fn() => include 'p2fixture://early.php');
denied(static fn() => require_once 'p2fixture://early.php');
denied(static fn() => eval('function p2_eval_effect() {} echo "eval body";'));
var_dump(function_exists('p2_eval_effect'));
denied(static fn() => require __DIR__ . '/cold.php');
var_dump(function_exists('p2_cold_effect'), class_exists('P2ColdClass', false));

if (opcache_get_status(false)) {
    $fixture = __DIR__ . '/warm.php';
    var_dump(opcache_compile_file($fixture), opcache_is_script_cached($fixture));
    var_dump(function_exists('p2_warm_effect'), class_exists('P2WarmClass', false));
    denied(static fn() => opcache_compile_file($fixture));
    denied(static fn() => require $fixture);
    var_dump(function_exists('p2_warm_effect'), class_exists('P2WarmClass', false));
}
