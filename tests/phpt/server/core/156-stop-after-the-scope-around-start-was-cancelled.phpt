--TEST--
HttpServer: stop() after a cancellation that start() has outlived lets the later requests end, then cancels them
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=100
--FILE--
<?php
/* A scope made by Scope::inherit() lets start() go on when it is cancelled, but the scope of the
 * handlers is cancelled with it. The requests that come later are owed what stop() owes to any:
 * setShutdownTimeout() to end by themselves, then a cancellation that runs their finally blocks. The
 * short grace cannot stand in for that timeout. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;

require __DIR__ . '/../_free_port.inc';

$port = tas_free_port();

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
        ->setShutdownTimeout(1)
);

$server->addHttpHandler(static function ($request, $response): void {
    $path = $request->getPath();

    try {
        delay(['/in-flight' => 300, '/short' => 700, '/long' => 20000][$path]);
        echo "$path has ended by itself\n";
    } finally {
        delay(20);
        echo "$path: finally\n";
    }

    $response->setBody('ok');
});

$around = Scope::inherit();
$start = $around->spawn(static fn() => $server->start());
delay(50);

$clients = [];
$send = static function (string $path) use (&$clients, $port): void {
    $clients[] = $client = stream_socket_client("tcp://127.0.0.1:$port");
    fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
    delay(100);
};

/* Without a request in flight the empty scope of the handlers would be closed, not just cancelled.
 * This one is let go on, as start() is. */
$send('/in-flight');
$around->cancel();
delay(400);

$send('/short');
$send('/long');

$started = hrtime(true);
$server->stop();
await($start);
$ms = (hrtime(true) - $started) / 1e6;
echo $ms >= 900 && $ms < 3500 ? "start() has returned after the timeout\n" : "start() has returned after $ms ms\n";
?>
--EXPECT--
/in-flight has ended by itself
/in-flight: finally
/short has ended by itself
/short: finally
/long: finally
start() has returned after the timeout
