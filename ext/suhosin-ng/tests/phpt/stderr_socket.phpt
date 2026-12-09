--TEST--
suhosin-ng can start and log to stderr inherited as a Unix socket
--SKIPIF--
<?php
if (!is_file(getenv('SUHOSIN_NG_TEST_EXTENSION') ?: '')) die('skip set SUHOSIN_NG_TEST_EXTENSION');
?>
--FILE--
<?php
require __DIR__ . '/child.inc';
$child = proc_open([
    PHP_BINARY, '-n',
    '-d', 'zend_extension=' . getenv('SUHOSIN_NG_TEST_EXTENSION'),
    '-d', 'suhosin-ng.policy_file=' . __DIR__ . '/deny.json',
    '-d', 'suhosin-ng.mode=observe',
    '-r', 'echo "native output\n";',
], [1 => ['pipe', 'w'], 2 => ['socket']], $pipes);
echo stream_get_contents($pipes[1]);
echo implode(' ', array_column(suhosinEvents(stream_get_contents($pipes[2])), 'decision')), "\n";
fclose($pipes[1]);
fclose($pipes[2]);
echo 'exit=', proc_close($child), "\n";
?>
--EXPECT--
native output
would_deny
exit=0
