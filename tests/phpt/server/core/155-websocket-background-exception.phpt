--TEST--
HttpServer: an exception nobody catches in a coroutine of a WebSocket handler closes that connection only
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!class_exists('TrueAsync\WebSocket')) die('skip WebSocket not built');
?>
--FILE--
<?php
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
require __DIR__ . '/../../websocket/_ws_client.inc';

$port = tas_free_port();

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
        ->setWsPingIntervalMs(0)
);

$server->addWebSocketHandler(static function ($socket, $request): void {
    if ($request->getPath() === '/background') {
        spawn(static function (): void {
            delay(50);
            throw new RuntimeException('background');
        });
    }

    while (($message = $socket->recv()) !== null) {
        $socket->send("echo $message->data");
    }
});
$server->addHttpHandler(static fn($request, $response) => $response->setBody('ok'));

spawn(static function () use ($server, $port): void {
    delay(50);
    $other = ws_open($port, '/other');
    $background = ws_open($port, '/background');
    delay(200);
    ws_write($other, 'still here');
    echo ws_await($other), "\n";
    ws_take($background, 1 << 16, true);
    echo feof($background) ? "closed\n" : "open\n";
    $server->stop();
});

$server->start();
echo "start() returned\n";
?>
--EXPECTF--

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: background (in %s:%d) in %s on line %d
echo still here
closed
start() returned
