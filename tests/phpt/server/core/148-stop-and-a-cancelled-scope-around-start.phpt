--TEST--
HttpServer: stop() after a taken exception, and a cancellation of the scope around start()
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* A cancellation of the scope that ends start() cancels the requests at once, also when stop() waits
 * already. A scope made by Scope::inherit() lets its coroutines go on when it is cancelled: the server
 * serves on, and stop() gives the requests their timeout. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

function run(string $title, Scope $around, callable $end): void
{
    echo $title, "\n";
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
            spawn(static fn() => throw new RuntimeException('taken'));
            delay(20000);
        }

        try {
            delay(1000);
            echo "the request has ended by itself\n";
        } finally {
            echo "finally\n";
        }
    });

    $around->setChildScopeExceptionHandler(static function (): void {});
    $start = $around->spawn(static fn() => $server->start());
    delay(50);

    $clients = [];

    foreach (['/throw', '/request'] as $path) {
        $clients[] = $client = stream_socket_client("tcp://127.0.0.1:$port");
        fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
        delay(100);
    }

    $end($around, $server, $start);

    try {
        await($start);
    } catch (Async\AsyncCancellation) {
    }
}

run('cancel()', new Scope(), static fn($around, $server) => $around->cancel());

run('stop(), then cancel()', new Scope(), static function ($around, $server): void {
    $server->stop();
    delay(100);
    $around->cancel();
});

run('cancel() of a scope that lets start() go on, then stop()', Scope::inherit(), static function ($around, $server): void {
    $around->cancel();
    $server->stop();
});

run('cancel() of such a scope, then of start()', Scope::inherit(), static function ($around, $server, $start): void {
    $around->cancel();
    delay(100);
    $start->cancel();
});
?>
--EXPECT--
cancel()
finally
stop(), then cancel()
finally
cancel() of a scope that lets start() go on, then stop()
the request has ended by itself
finally
cancel() of such a scope, then of start()
the request has ended by itself
finally
