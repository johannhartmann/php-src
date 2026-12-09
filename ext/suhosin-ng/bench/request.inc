<?php
function bench_calc(int $value, string $channel): int {
    return (($value * 131 + 19) ^ strlen($channel)) & 65535;
}

function bench_render(): string {
    $query = htmlspecialchars($_GET['q'] ?? '', ENT_QUOTES, 'UTF-8');
    $items = unserialize('a:3:{i:0;s:5:"Apple";i:1;s:4:"Pear";i:2;s:5:"Peach";}');
    $rows = [];
    foreach ($items as $index => $item) {
        $rows[] = ['name' => htmlspecialchars($item, ENT_QUOTES, 'UTF-8'), 'price' => 11 + $index * 4];
    }
    return json_encode(['q' => $query, 'revision' => bench_calc(15, 'view'), 'items' => $rows], JSON_THROW_ON_ERROR);
}

switch ($_GET['case'] ?? 'view') {
case 'memory':
    $page = bench_render();
    echo json_encode([strlen($page), memory_get_peak_usage(), memory_get_peak_usage(true)], JSON_THROW_ON_ERROR);
    break;
case 'oparrays':
    foreach (glob(__DIR__ . '/unit/*.php') as $unit) {
        opcache_compile_file($unit);
    }
    $cached = array_filter(opcache_get_status(true)['scripts'], static fn($script) => str_contains($script['full_path'], '/unit/'));
    echo json_encode([count($cached), array_sum(array_column($cached, 'memory_consumption'))], JSON_THROW_ON_ERROR);
    break;
case 'hot':
    $work = (int) ($_GET['work'] ?? 3000);
    $channel = $_GET['channel'] ?? 'hot';
    $value = 7;
    try {
        for ($i = 0; $i < $work; $i++) {
            $value = bench_calc($value + $i, $channel);
        }
    } catch (SuhosinNg\Violation $error) {
        echo 'hot:denied';
        break;
    }
    echo "hot:$value";
    break;
case 'form':
    echo json_encode([count($_POST), $_POST['field0'] ?? null, array_sum(array_column($_FILES, 'size'))], JSON_THROW_ON_ERROR);
    break;
case 'event':
    $denied = 0;
    for ($i = 0; $i < (int) ($_GET['count'] ?? 1); $i++) {
        try {
            bench_calc($i, 'decline:fixture');
        } catch (SuhosinNg\Violation $error) {
            $denied++;
        }
    }
    echo "events:$denied";
    break;
default:
    echo bench_render();
}
