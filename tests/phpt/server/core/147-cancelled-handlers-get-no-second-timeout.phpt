--TEST--
HttpServer: handlers that are cancelled already are not given setShutdownTimeout() again
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=500
--FILE--
<?php
/* A handler that swallows its cancellation is ended after async.shutdown_grace. The timeout is the wait
 * before a cancellation, and here it has come: from the scope around start(), or from an exception
 * thrown beside start() while stop() waited. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

function run(string $title, callable $end, ?Scope $around = null): void
{
    $port = tas_free_port();
    $server = new HttpServer(
        (new HttpServerConfig())
            ->addListener('127.0.0.1', $port)
            ->setReadTimeout(20)
            ->setWriteTimeout(20)
            ->setShutdownTimeout(6)
    );

    $server->addHttpHandler(static function ($request, $response): void {
        while (true) {
            try {
                delay(20000);
            } catch (Throwable) {
            }
        }
    });

    if ($around === null) {
        $around = new Scope();
        $around->setChildScopeExceptionHandler(static function (): void {});
    }

    $start = $around->spawn(static fn() => $server->start());
    delay(50);

    $clients = [];

    foreach (['/another', '/stubborn'] as $path) {
        if ($path === '/another' && $title !== 'an exception during stop()') {
            continue;
        }

        $clients[] = $client = stream_socket_client("tcp://127.0.0.1:$port");
        fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
        delay(50);
    }

    $started = hrtime(true);
    $end($around, $server);

    try {
        await($start);
    } catch (Async\AsyncCancellation) {
    }

    $ms = (hrtime(true) - $started) / 1e6;
    echo $title, ': ', $ms < 4000 ? "no second timeout\n" : "start() took $ms ms\n";
}

run('the scope around start() cancelled', static fn($around, $server) => $around->cancel());

/* The exception is thrown beside start(), and a scope further out takes it. */
$outer = new Scope();
$outer->setChildScopeExceptionHandler(static function (): void {});
run('an exception during stop()', static function ($around, $server): void {
    $around->spawn(static function (): void {
        delay(1000);
        throw new RuntimeException('thrown during stop()');
    });
    $server->stop();
}, Scope::inherit($outer));
?>
--EXPECT--
the scope around start() cancelled: no second timeout
an exception during stop(): no second timeout
