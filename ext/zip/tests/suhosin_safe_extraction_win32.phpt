--TEST--
ZipArchive directory-bound extraction rejects Windows parent traversal
--EXTENSIONS--
zip
--SKIPIF--
<?php
if (PHP_OS_FAMILY !== 'Windows') die('skip Windows only');
?>
--FILE--
<?php
$base = __DIR__ . '/suhosin-safe-zip-win32';
mkdir($base);
$zip = new ZipArchive();
$zip->open($base . '/test.zip', ZipArchive::CREATE);
$zip->addFromString('nested/file.txt', 'ok');
$zip->addFromString('..\\escape.txt', 'escape');
$zip->close();
$zip->open($base . '/test.zip');
var_dump(@$zip->extractTo($base . '/out'));
var_dump(file_get_contents($base . '/out/nested/file.txt'));
var_dump(file_exists($base . '/escape.txt'));
?>
--CLEAN--
<?php
$base = __DIR__ . '/suhosin-safe-zip-win32';
@unlink($base . '/out/nested/file.txt');
@rmdir($base . '/out/nested');
@rmdir($base . '/out');
@unlink($base . '/test.zip');
@rmdir($base);
?>
--EXPECT--
bool(false)
string(2) "ok"
bool(false)
