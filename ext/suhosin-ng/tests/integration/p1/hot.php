<?php

function p1_hot($unused) {
    return 17;
}

function p1_call($target, $arg) {
    return $target($arg);
}

function p1_hot_run(int $iterations): array {
    $allow = 0;
    $deny = 0;
    for ($i = 0; $i < $iterations; $i++) {
        $arg = ($i & 63) !== 63 ? 'allowed' : 'blocked';
        foreach (['strlen', 'p1_hot'] as $target) {
            try {
                $allow += p1_call($target, $arg);
            } catch (Exception $e) {
                if ($e->getMessage() !== 'P1 denied') {
                    throw $e;
                }
                $deny++;
            }
        }
    }
    return [$allow, $deny];
}

$before = opcache_get_status(false)['jit'];
[$allow, $deny] = p1_hot_run(512);
$after = opcache_get_status(false)['jit'];
var_dump($allow, $deny, $before['on'], $after['on'], $after['buffer_free'] < $before['buffer_free']);
