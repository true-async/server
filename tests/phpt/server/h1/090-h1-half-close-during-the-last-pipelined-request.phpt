--TEST--
A client that shuts its write half while the last of its pipelined requests is handled gets the answer to that one too
--EXTENSIONS--
true_async_server
true_async
sockets
--FILE--
<?php
/* As h1/079, but the FIN arrives late: the second request is out of the buffer and its handler
 * waits. A request that nothing was sent ahead of is another matter, see h1/077. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;
use function Async\delay;

require_once __DIR__ . '/../_free_port.inc';

$port = tas_free_port();
$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(10)
        ->setWriteTimeout(10)
);

$is_last_handled = $is_shut = false;

$server->addHttpHandler(function ($req, $res) use (&$is_last_handled, &$is_shut) {
    if ($req->getPath() === '/last') {
        $is_last_handled = true;

        while (!$is_shut) {
            delay(1);
        }

        /* The server has read the FIN by the end of this. */
        delay(100);
    }

    $res->setBody('answer' . $req->getPath())->end();
});

$client = spawn(function () use ($port, $server, &$is_last_handled, &$is_shut) {
    delay(30);
    $sock = socket_create(AF_INET, SOCK_STREAM, SOL_TCP);
    socket_connect($sock, '127.0.0.1', $port);
    socket_write($sock, "GET /first HTTP/1.1\r\nHost: x\r\n\r\nGET /last HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");

    while (!$is_last_handled) {
        delay(1);
    }

    socket_shutdown($sock, 1);
    $is_shut = true;

    $got = '';
    while (($piece = socket_read($sock, 4096)) !== false && $piece !== '') {
        $got .= $piece;
    }
    socket_close($sock);

    echo str_contains($got, 'answer/first') ? "first answered\n" : "first missing\n";
    echo str_contains($got, 'answer/last') ? "last answered\n" : "last missing\n";
    $server->stop();
});

spawn(function () use ($server) {
    delay(8000);
    if ($server->isRunning()) {
        echo "safety stop\n";
        $server->stop();
    }
});

$server->start();
await($client);
?>
--EXPECT--
first answered
last answered
