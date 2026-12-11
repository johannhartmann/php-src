--TEST--
Phar extraction does not follow a pre-existing symlink component
--EXTENSIONS--
phar
--INI--
phar.readonly=0
--SKIPIF--
<?php
if (!function_exists('symlink')) die('skip symlink unavailable');
?>
--FILE--
<?php
$base = __DIR__ . '/suhosin-safe-phar';
mkdir($base);
mkdir($base . '/outside');
$archive = new PharData($base . '/test.tar');
$archive->addFromString('nested/file.txt', 'ok');
mkdir($base . '/normal');
var_dump($archive->extractTo($base . '/normal'));
var_dump(file_get_contents($base . '/normal/nested/file.txt'));
mkdir($base . '/linked');
symlink($base . '/outside', $base . '/linked/nested');
try {
    $archive->extractTo($base . '/linked', null, true);
} catch (PharException $e) {
    echo "blocked\n";
}
var_dump(file_exists($base . '/outside/file.txt'));
?>
--CLEAN--
<?php
$base = __DIR__ . '/suhosin-safe-phar';
@unlink($base . '/normal/nested/file.txt');
@rmdir($base . '/normal/nested');
@rmdir($base . '/normal');
@unlink($base . '/linked/nested');
@rmdir($base . '/linked');
@unlink($base . '/test.tar');
@rmdir($base . '/outside');
@rmdir($base);
?>
--EXPECT--
bool(true)
string(2) "ok"
blocked
bool(false)
