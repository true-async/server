--TEST--
HTTP/1: a Transfer-Encoding other than one "chunked" is refused with 400 and never reaches a handler
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The server decodes chunked and nothing else, so "gzip, chunked" would give the
 * handler a body still compressed, with nothing to say so. */

require_once __DIR__ . '/../_free_port.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
$server->addHttpHandler(fn($req, $res) => $res->setBody('body=' . $req->getBody()));

$client = spawn(function () use ($server, $port) {
    usleep(50000);

    foreach ([
        ['chunked'], ['Chunked'],
        ['gzip, chunked'], ['gzip', 'chunked'], ['chunked', 'chunked'], ['chunked, chunked'],
        ['chunked;x=1'], ['chunkedx'], ['gzip'], ['identity'],
    ] as $values) {
        $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
        $fields = implode('', array_map(fn($value) => "Transfer-Encoding: $value\r\n", $values));
        fwrite($fp, "POST / HTTP/1.1\r\nHost: x\r\nConnection: close\r\n{$fields}\r\n5\r\nhello\r\n0\r\n\r\n");
        [$head, $body] = explode("\r\n\r\n", stream_get_contents($fp), 2) + [1 => ''];
        fclose($fp);
        echo json_encode($values), ': ', substr($head, 9, 3), ' ', trim($body), "\n";
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
["chunked"]: 200 body=hello
["Chunked"]: 200 body=hello
["gzip, chunked"]: 400 Bad Request
["gzip","chunked"]: 400 Bad Request
["chunked","chunked"]: 400 Bad Request
["chunked, chunked"]: 400 Bad Request
["chunked;x=1"]: 400 Bad Request
["chunkedx"]: 400 Bad Request
["gzip"]: 400 Bad Request
["identity"]: 400 Bad Request
