--TEST--
HttpServer: a fatal error outside every request ends a server without workers with its transport closed
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The error of a coroutine in a scope of its own ends every coroutine, start() among them. start() left its listener
 * and connections armed for request shutdown: a debug build failed an assertion
 * ("The event loop must be stopped"), a release build could read from a client
 * after the object store was gone and crash. */
use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));

$server->addHttpHandler(function ($req, $res) {
    $scope = new Scope();
    $scope->spawn(function () {
        $data = str_repeat('x', 40 * 1024 * 1024);
        echo strlen($data);
    });
    delay(1000);
});

register_shutdown_function(function () {
    echo "shutdown\n";
});

$idle = null;

spawn(function () use ($port, &$idle) {
    $idle = stream_socket_client("tcp://127.0.0.1:$port");
    delay(20);
    @file_get_contents("http://127.0.0.1:$port/");
});

$server->start();
echo "start() returned\n";
?>
--EXPECTF--
%AFatal error: Allowed memory size of 33554432 bytes exhausted%A
shutdown
