--TEST--
Bug #70019 Files extracted from archive may be placed outside of destination directory
--EXTENSIONS--
phar
zlib
--FILE--
<?php
$dir = __DIR__."/bug70019";
$phar = new PharData(__DIR__."/bug70019.zip");
if(!is_dir($dir)) {
  mkdir($dir);
}
try {
  $phar->extractTo($dir);
} catch (PharException $e) {
  echo "unsafe path rejected\n";
}
var_dump(file_exists("$dir/ThisIsATestFile.txt"));
?>
--CLEAN--
<?php
$dir = __DIR__."/bug70019";
@unlink("$dir/ThisIsATestFile.txt");
rmdir($dir);
?>
--EXPECT--
unsafe path rejected
bool(false)
