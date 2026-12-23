--TEST--
HTTP/1: the unread part of a streamed body is freed with the answer, not with the connection
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The queue of a streamed body can hold as much as setMaxBodySize. Once the
 * request is answered nobody will read it, but the connection may stay open:
 * for the rest of the body after an early answer, or for the lingering close
 * after a refusal. The client below keeps its side open in both. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;
use function Async\delay;

require_once __DIR__ . '/../_free_port.inc';

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setBodyStreamingEnabled(true)
    ->setMaxBodySize(8 << 20)
    ->setReadTimeout(10)
    ->setWriteTimeout(10));

$server->addHttpHandler(function ($req, $res) {
    delay($req->getPath() === '/early' ? 400 : 5000);
    $res->setStatusCode(200)->setBody('ok')->end();
});

$client = spawn(function () use ($port, $server) {
    delay(50);

    $mib = str_repeat('x', 1 << 20);
    $frame = dechex(strlen($mib)) . "\r\n" . $mib . "\r\n";

    foreach (['/early' => 6, '/refused' => 9] as $path => $frames) {
        $before = memory_get_usage();
        $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
        stream_set_timeout($fp, 5);
        fwrite($fp, "POST $path HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n");

        for ($i = 0; $i < $frames; $i++) {
            fwrite($fp, $frame);
        }

        $status = explode(' ', (string) fgets($fp))[1] ?? 'closed';
        delay(100);
        $held = memory_get_usage() - $before;
        echo "$path: $status, ", $held < (2 << 20) ? 'freed' : 'holds ' . round($held / (1 << 20)) . ' MiB', "\n";
        fclose($fp);
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
/early: 200, freed
/refused: 413, freed
