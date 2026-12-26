--TEST--
HttpServer pool: a fatal error of the parent while the log writes to a pipe that nobody reads
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (PHP_OS_FAMILY === 'Windows') die('skip no sleep command');
?>
--FILE--
<?php
/* The log thread gives up on the write after its time limit. The parent does not wait for that after a fatal error, and has
 * freed the server by then: the log thread read the freed memory, which AddressSanitizer reports. */
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

$reader = proc_open(['sleep', '30'], [0 => ['pipe', 'r']], $pipes);
stream_set_blocking($pipes[0], false);

while (@fwrite($pipes[0], str_repeat('x', 4096)) > 0);

stream_set_blocking($pipes[0], true);

$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setLogSeverity(\TrueAsync\LogSeverity::INFO)
    ->setLogStream($pipes[0])
    ->setWorkers(2)
    ->setShutdownTimeout(2)
    ->setBootloader(static function (): void {});

$server = new HttpServer($config);
$server->addHttpHandler(function ($req, $res) { $res->setBody('pong'); });

register_shutdown_function(static function () use ($reader): void {
    echo "shutdown function\n";
    proc_terminate($reader, 9);
});

spawn(function () use ($port) {
    for ($i = 0; $i < 50 && @file_get_contents("http://127.0.0.1:$port/") !== 'pong'; $i++) {
        delay(100);
    }

    echo "up\n";
    eval('function tas_dup() {}');
    eval('function tas_dup() {}');
});

$server->start();
echo "start returned\n";
?>
--EXPECTF--
up

Fatal error: Cannot redeclare function tas_dup() %s
[true-async-server] worker exited
[true-async-server] worker exited
[true-async-server] pool parent: fatal error, worker threads joined
shutdown function%r(
http_server log sink failed: write completion exception, dropped=1)?%r
