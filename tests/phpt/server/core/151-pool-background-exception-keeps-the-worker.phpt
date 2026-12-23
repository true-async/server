--TEST--
HttpServer pool: an exception nobody catches in a coroutine of a handler does not end the worker
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* A worker that ends says so on stderr, and with both gone nothing answers. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
require __DIR__ . '/_background_exception.inc';

$port = tas_free_port();

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
        ->setWorkers(2)
);

$server->addHttpHandler(static function ($request, $response): void {
    $path = $request->getPath();

    if ($path === '/background') {
        spawn(static function (): void {
            delay(50);
            throw new RuntimeException('background');
        });
    }

    if ($path === '/in-flight') {
        delay(700);
    }

    $response->setBody('ok');
});

spawn(static function () use ($server, $port): void {
    for ($i = 0; $i < 100 && request($port, '/up') !== '/up: 200 ok'; $i++) {
        delay(50);
    }

    $in_flight = [];

    for ($i = 0; $i < 8; $i++) {
        $in_flight[] = spawn(static fn() => request($port, '/in-flight'));
    }

    delay(100);
    $background = [];

    for ($i = 0; $i < 8; $i++) {
        $background[] = request($port, '/background');
    }

    echo implode(', ', array_unique($background)), "\n";
    echo implode(', ', array_unique(array_map(static fn($task) => await($task), $in_flight))), "\n";
    echo request($port, '/later'), "\n";
    echo "stop\n";
    $server->stop();
});

$server->start();
echo "start() returned\n";
?>
--EXPECTREGEX--
^(?:\s*Warning: \[true-async-server\] uncaught exception in a background coroutine: RuntimeException: background \(in [^\n]*:\d+\) in [^\n]* on line \d+\s*|\/background: 200 ok\n){9}\s*\/in-flight: 200 ok
\/later: 200 ok
stop
(?:\[true-async-server\] worker exited\n)*start\(\) returned$
