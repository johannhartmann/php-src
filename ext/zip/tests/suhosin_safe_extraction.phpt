--TEST--
ZipArchive extraction rejects traversal and pre-existing symlink components
--EXTENSIONS--
zip
--SKIPIF--
<?php
if (!function_exists('symlink')) die('skip symlink unavailable');
?>
--FILE--
<?php
$base = __DIR__ . '/suhosin-safe-zip';
mkdir($base);
mkdir($base . '/outside');
$zip = new ZipArchive();
$zip->open($base . '/direct.zip', ZipArchive::CREATE);
$zip->addFromString('nested/file.txt', 'ok');
$zip->addFromString('../escape.txt', 'escape');
$zip->close();
$zip->open($base . '/direct.zip');
var_dump(@$zip->extractTo($base . '/direct'));
var_dump(file_exists($base . '/escape.txt'));
var_dump(file_get_contents($base . '/direct/nested/file.txt'));

$zip = new ZipArchive();
$zip->open($base . '/link.zip', ZipArchive::CREATE);
$zip->addFromString('link/escaped.txt', 'escape');
$zip->close();
mkdir($base . '/linked');
symlink($base . '/outside', $base . '/linked/link');
$zip->open($base . '/link.zip');
var_dump(@$zip->extractTo($base . '/linked'));
var_dump(file_exists($base . '/outside/escaped.txt'));

$zip = new ZipArchive();
$zip->open($base . '/absolute.zip', ZipArchive::CREATE);
$zip->addFromString('/absolute.txt', 'escape');
$zip->close();
$zip->open($base . '/absolute.zip');
var_dump(@$zip->extractTo($base . '/absolute'));
var_dump(file_exists('/absolute.txt'));

$zip = new ZipArchive();
$zip->open($base . '/archive-link.zip', ZipArchive::CREATE);
$zip->addFromString('created-link', '../outside');
$zip->setExternalAttributesName('created-link', ZipArchive::OPSYS_UNIX, 0120777 << 16);
$zip->addFromString('created-link/escaped.txt', 'escape');
$zip->close();
$zip->open($base . '/archive-link.zip');
var_dump(@$zip->extractTo($base . '/archive-link'));
var_dump(is_link($base . '/archive-link/created-link'));
var_dump(file_exists($base . '/outside/escaped.txt'));
?>
--CLEAN--
<?php
$base = __DIR__ . '/suhosin-safe-zip';
@unlink($base . '/direct/nested/file.txt');
@rmdir($base . '/direct/nested');
@rmdir($base . '/direct');
@unlink($base . '/linked/link');
@rmdir($base . '/linked');
@rmdir($base . '/absolute');
@unlink($base . '/archive-link/created-link');
@rmdir($base . '/archive-link');
@unlink($base . '/direct.zip');
@unlink($base . '/link.zip');
@unlink($base . '/absolute.zip');
@unlink($base . '/archive-link.zip');
@rmdir($base . '/outside');
@rmdir($base);
?>
--EXPECT--
bool(false)
bool(false)
string(2) "ok"
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
bool(false)
