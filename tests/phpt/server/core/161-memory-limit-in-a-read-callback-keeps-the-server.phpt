--TEST--
HttpServer: memory the server takes for unfinished requests past memory_limit does not end a coroutine of the application
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* The parser keeps the head of a request that is still arriving. When one of
 * those allocations passed memory_limit, the engine left the error for the next
 * PHP code to run: here the background coroutine, which the error ended, and
 * the server with it. */
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

const LIMIT = 32 * 1024 * 1024;
const CHUNK = 2 * 1024 * 1024;

$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
$server->addHttpHandler(fn ($req, $res) => $res->setBody('pong'));

$running = true;

spawn(function () use (&$running) {
    while ($running) {
        delay(1);
    }
});

spawn(function () use ($server, $port, &$running) {
    $head = "GET / HTTP/1.1\r\nHost: localhost\r\n";

    for ($i = 0; $i < 60; $i++) {
        $head .= "X-Header-$i: " . str_repeat('v', 100) . "\r\n";
    }

    $clients = [];

    for ($i = 0; $i < 400; $i++) {
        $clients[] = stream_socket_client("tcp://127.0.0.1:$port");
    }

    delay(100);
    $ballast = [];

    while (memory_get_usage(true) + CHUNK <= LIMIT) {
        $ballast[] = str_repeat('x', 1500000);
    }

    foreach ($clients as $client) {
        fwrite($client, $head);
    }

    for ($i = 0; $i < 100 && memory_get_usage(true) <= LIMIT; $i++) {
        delay(20);
    }

    echo 'past the limit: ', var_export(memory_get_usage(true) > LIMIT, true), "\n";
    $ballast = $clients = [];
    delay(100);
    echo file_get_contents("http://127.0.0.1:$port/"), "\n";
    $running = false;
    $server->stop();
});

$server->start();
echo "Done\n";
?>
--EXPECT--
past the limit: true
pong
Done
