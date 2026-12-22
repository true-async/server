--TEST--
HttpServer: an exception nobody catches, thrown in a coroutine of a handler, ends the server without touching freed memory
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
exec('curl --version 2>&1', $out, $rc);
if ($rc !== 0) die('skip curl CLI not available');
?>
--FILE--
<?php
/* The exception cancels every scope of the thread, that of the server included,
 * while start() is yet to drain it. Without AddressSanitizer a use after free here
 * mostly goes unseen. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
);

$server->addHttpHandler(static function ($request, $response): void {
    spawn(static function (): void {
        delay(20);
        throw new RuntimeException('nobody catches it');
    });
    delay(5000);
    $response->setStatusCode(200)->setBody('late');
});

spawn(static function () use ($port, $server): void {
    delay(50);
    proc_open("curl -s --max-time 3 http://127.0.0.1:$port/", [1 => ['file', PHP_OS_FAMILY === 'Windows' ? 'NUL' : '/dev/null', 'w']], $pipes);
    delay(10000);
    echo "the request has not ended the server\n";
    $server->stop();
});

$server->start();
echo "start() returned\n";
?>
--EXPECTF--
start() returned
%AFatal error: Uncaught RuntimeException: nobody catches it in %s:%d
Stack trace:
%A
