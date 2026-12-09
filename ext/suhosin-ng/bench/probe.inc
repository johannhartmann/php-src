<?php
$opcache = opcache_get_status(false);
$lost = null;
if (extension_loaded('suhosin-ng')) {
    ob_start();
    phpinfo(INFO_MODULES);
    $info = strip_tags(ob_get_clean());
    if (preg_match('/Event losses in this process\s*(\d+)/', $info, $match)) {
        $lost = (int) $match[1];
    }
}
echo json_encode([
    'pid' => getmypid(), 'protected' => extension_loaded('suhosin-ng'), 'lost' => $lost,
    'jit' => $opcache['jit'] ?? null, 'misses' => $opcache['opcache_statistics']['misses'] ?? null,
    'cached' => opcache_is_script_cached(__DIR__ . '/request.php'),
], JSON_THROW_ON_ERROR);
