--TEST--
HttpServer: stop() after an exception handler has taken an exception lets the requests end, then cancels them
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The exception cancels the scope of the handlers, but the exception handler takes it and the server
 * goes on. The requests that come later are owed what stop() owes to any: setShutdownTimeout() to end
 * by themselves, then a cancellation that runs their finally blocks. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

function run(bool $requestScope): void
{
    $port = tas_free_port();
    echo $requestScope ? "a scope for each request\n" : "one scope for all\n";

    $server = new HttpServer(
        (new HttpServerConfig())
            ->addListener('127.0.0.1', $port)
            ->setReadTimeout(5)
            ->setWriteTimeout(5)
            ->setShutdownTimeout(1)
            ->setRequestScope($requestScope)
    );

    $server->addHttpHandler(static function ($request, $response): void {
        $path = $request->getPath();

        if ($path === '/throw') {
            spawn(static fn() => throw new RuntimeException('taken'));
            delay(5000);
        }

        try {
            delay($path === '/short' ? 500 : 20000);
            echo "$path has ended by itself\n";
        } finally {
            delay(20);
            echo "$path: finally\n";
        }

        $response->setBody('ok');
    });

    $around = new Scope();
    $around->setChildScopeExceptionHandler(static function ($scope, $coroutine, $exception): void {
        echo "the exception handler: ", $exception->getMessage(), "\n";
    });

    $start = $around->spawn(static fn() => $server->start());
    delay(50);

    $clients = [];

    foreach (['/throw', '/short', '/long'] as $path) {
        $clients[] = $client = stream_socket_client("tcp://127.0.0.1:$port");
        fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
        delay(100);
    }

    $started = hrtime(true);
    $server->stop();
    await($start);
    $ms = (hrtime(true) - $started) / 1e6;
    echo $ms >= 900 && $ms < 3500 ? "start() has returned after the timeout\n" : "start() has returned after $ms ms\n";
}

run(true);
run(false);
?>
--EXPECT--
a scope for each request
the exception handler: taken
/short has ended by itself
/short: finally
/long: finally
start() has returned after the timeout
one scope for all
the exception handler: taken
/short has ended by itself
/short: finally
/long: finally
start() has returned after the timeout
