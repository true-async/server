--TEST--
HttpServer: an exception nobody catches in a coroutine of a handler, while stop() waits, does not cut off another request
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=100
--FILE--
<?php
/* The exception cancels the request it belongs to. The other one has setShutdownTimeout() to end by
 * itself, and stop() is over when it has. */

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
        ->setReadTimeout(20)
        ->setWriteTimeout(20)
        ->setShutdownTimeout(6)
);

$server->addHttpHandler(static function ($request, $response): void {
    if ($request->getPath() === '/throw') {
        spawn(static function (): void {
            delay(500);
            throw new RuntimeException('thrown during stop()');
        });
        delay(20000);
    }

    delay(1200);
    $response->setBody('ended by itself');
});

$start = spawn(static fn() => $server->start());
delay(50);
$throwing = spawn(static fn() => request($port, '/throw'));
$other = spawn(static fn() => request($port, '/other'));
delay(200);

$started = hrtime(true);
$server->stop();
await($start);
$ms = (hrtime(true) - $started) / 1e6;

echo await($throwing), "\n";
echo await($other), "\n";
echo $ms < 4000 ? "start() has not waited for the timeout\n" : "start() has returned after $ms ms\n";
?>
--EXPECTF--

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: thrown during stop() (in %s:%d) in %s on line %d
/throw: 500 Internal Server Error
/other: 200 ended by itself
start() has not waited for the timeout
