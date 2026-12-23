--TEST--
HttpServer: start() waits for the finally block of a handler that an uncaught exception beside start() has cancelled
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
/* The exception cancels the scope around start(), and the scope of the handlers with it, before
 * start() drains the latter: a cancelled scope counts as completed, though the handler is still in
 * its finally block. */

use Async\AsyncCancellation;
use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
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
    $GLOBALS['throw'] = true;

    try {
        delay(5000);
    } finally {
        delay(100);
        echo "the handler is over\n";
    }
});

spawn(static function () use ($port, $server): void {
    delay(50);
    proc_open("curl -s --max-time 3 http://127.0.0.1:$port/", [1 => ['file', PHP_OS_FAMILY === 'Windows' ? 'NUL' : '/dev/null', 'w']], $pipes);
    delay(10000);
    echo "the exception has not ended the server\n";
    $server->stop();
});

/* One scope for both: the exception then reaches the handlers before start() goes on. */
$around = new Scope();
$around->spawn(static function (): void {
    while (!isset($GLOBALS['throw'])) {
        delay(5);
    }

    delay(20);
    throw new RuntimeException('nobody catches it');
});
$start = $around->spawn(static function () use ($server): void {
    try {
        $server->start();
    } finally {
        echo "start() returned\n";
    }
});

try {
    await($start);
} catch (AsyncCancellation) {
}
?>
--EXPECTF--
the handler is over
start() returned
%AFatal error: Uncaught RuntimeException: nobody catches it in %s:%d
Stack trace:
%A
