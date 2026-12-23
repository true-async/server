--TEST--
HTTP/1: an Upgrade offer other than a WebSocket is ignored and the request served over HTTP/1.1
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* Upgrade is an offer the server may ignore (RFC 9110 §7.8). Java's HttpClient
 * and `curl --http2` offer h2c on every plaintext request. Both servers here
 * answer such a request, its body included, and the one after it on the same
 * connection; one of them has a WebSocket handler. */

require_once __DIR__ . '/../_free_port.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\RateLimit;
use function Async\spawn;
use function Async\await;
use function Async\delay;

$h2c = "Connection: Upgrade, HTTP2-Settings\r\nUpgrade: h2c\r\nHTTP2-Settings: AAEAAEAAAAIAAAAAAAMAAAAAAAQBAAAAAAUAAEAAAAYABgAA\r\n";

$cases = [
    'h2c GET'                => "GET /1 HTTP/1.1\r\nHost: x\r\n$h2c\r\n",
    'h2c POST'               => "POST /2 HTTP/1.1\r\nHost: x\r\n{$h2c}Content-Length: 5\r\n\r\nhello",
    'h2c chunked POST'       => "POST /3 HTTP/1.1\r\nHost: x\r\n{$h2c}Transfer-Encoding: chunked\r\n\r\n5\r\nhello\r\n0\r\n\r\n",
    'websocket, not asked for in Connection' => "GET /4 HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\n\r\n",
];

foreach ([false, true] as $with_websocket) {
    $port = tas_free_port();
    $server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
    $server->addRateLimit((new RateLimit(100, 60))->methods('POST')->name('posts'));
    $server->addHttpHandler(fn($req, $res) =>
        $res->setBody($req->getMethod() . ' ' . $req->getUri() . ' ' . $req->getBody() . ';'));

    if ($with_websocket) {
        if (!class_exists('TrueAsync\WebSocket')) {
            continue;
        }

        $server->addWebSocketHandler(function ($ws) {});
    }

    $client = spawn(function () use ($server, $port, $cases) {
        delay(50);

        foreach ($cases as $name => $request) {
            $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
            stream_set_timeout($fp, 2);
            fwrite($fp, $request . "GET /next HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
            $in = stream_get_contents($fp);
            fclose($fp);
            preg_match_all('~HTTP/1\.1 (\d+)~', $in, $statuses);
            preg_match_all('~(?:GET|POST) [^;]*;~', $in, $bodies);
            echo "$name: ", implode(' ', $statuses[1]), ' ', implode(' ', $bodies[0]), "\n";
        }

        $server->stop();
    });

    $server->start();
    await($client);
}
?>
--EXPECT--
h2c GET: 200 200 GET /1 ; GET /next ;
h2c POST: 200 200 POST /2 hello; GET /next ;
h2c chunked POST: 200 200 POST /3 hello; GET /next ;
websocket, not asked for in Connection: 200 200 GET /4 ; GET /next ;
h2c GET: 200 200 GET /1 ; GET /next ;
h2c POST: 200 200 POST /2 hello; GET /next ;
h2c chunked POST: 200 200 POST /3 hello; GET /next ;
websocket, not asked for in Connection: 200 200 GET /4 ; GET /next ;
