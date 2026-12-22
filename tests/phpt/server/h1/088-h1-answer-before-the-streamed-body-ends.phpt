--TEST--
HTTP/1: a handler that answers before its streamed body ends leaves the connection usable, and code that kept the request reads on
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!function_exists('proc_open')) die('skip needs proc_open');
?>
--FILE--
<?php
/* With body streaming a handler runs while its body arrives, and may answer and
 * return first. The parser goes on with the rest of the body, for which there is
 * no request any more. The rest is dropped, the request pipelined behind it and
 * the one after are served, and what is wrong with the rest closes the
 * connection without a second answer. The body limit, 3 MiB here,
 * holds for it too.
 *
 * A coroutine that kept $request still gets the whole body, or an exception
 * when the client leaves. The TLS side is tls/024, HTTP/2 is h2/082. */

require_once __DIR__ . '/../_free_port.inc';
require_once __DIR__ . '/_timed_client.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;
use function Async\delay;

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setBodyStreamingEnabled(true)
    ->setMaxBodySize(3 * 1024 * 1024));

$server->addHttpHandler(function ($req, $res) {
    if ($req->getPath() === '/keep') {
        spawn(function () use ($req) {
            $length = 0;

            try {
                while (($chunk = $req->readBody()) !== null) {
                    $length += strlen($chunk);
                }
                echo "kept request: read $length\n";
            } catch (\Throwable $e) {
                echo "kept request: read failed\n";
            }
        });
    }

    $res->setBody('early');
});

$client = spawn(function () use ($server, $port) {
    delay(50);

    foreach (['/early', '/early+leave', '/early+broken', '/early+long', '/keep', '/keep+leave'] as $path) {
        $line = h1_timed_client('tcp', $port, 'answered', 0, $path);
        delay(100);
        echo "$path: $line";
    }

    echo 'connections left: ', $server->getTelemetry()['active_connections'], "\n";
    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
/early: 200 200 200
/early+leave: 200
/early+broken: 200 closed
/early+long: 200 closed
kept request: read 1048576
/keep: 200 200 200
kept request: read failed
/keep+leave: 200
connections left: 0
