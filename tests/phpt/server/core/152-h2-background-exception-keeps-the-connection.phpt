--TEST--
HttpServer: an exception nobody catches in a coroutine of an HTTP/2 handler leaves the other streams alone
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
ob_start();
(new ReflectionExtension('true_async_server'))->info();
if (!str_contains(ob_get_clean(), 'HTTP/2')) die('skip HTTP/2 not built');
?>
--FILE--
<?php
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
require __DIR__ . '/../h2/_h2_client.inc';

$port = tas_free_port();

$server = new HttpServer(
    (new HttpServerConfig())->addListener('127.0.0.1', $port)->setReadTimeout(10)
);

$server->addHttpHandler(static function ($request, $response): void {
    if ($request->getPath() === '/background') {
        spawn(static function (): void {
            delay(50);
            throw new RuntimeException('background');
        });
    }

    if ($request->getPath() === '/in-flight') {
        delay(300);
    }

    $response->setBody($request->getPath());
});

spawn(static function () use ($server, $port): void {
    delay(50);
    $client = new H2TestClient('127.0.0.1', $port);

    $background = $client->sendRequest('GET', '/background', 'x');
    $in_flight = $client->sendRequest('GET', '/in-flight', 'x');

    [$status, $body] = $client->collectResponse($background);
    echo "$status $body\n";
    [$status, $body] = $client->collectResponse($in_flight);
    echo "$status $body\n";
    [$status, $body] = $client->collectResponse($client->sendRequest('GET', '/later', 'x'));
    echo "$status $body\n";

    $client->close();
    $server->stop();
});

$server->start();
echo "start() returned\n";
?>
--EXPECTF--
200 /background

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: background (in %s:%d) in %s on line %d
200 /in-flight
200 /later
start() returned
