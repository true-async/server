--TEST--
HTTP/1: Expect: 100-continue is answered before the body, once, and behind a pipelined response
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* A client that sends Expect holds its body back until a 100 or its own timeout,
 * a second in curl. The 100 comes for a sized and for a chunked body, with body
 * streaming on and off. It does not come for HTTP/1.0, which has no 1xx, without
 * a body to wait for, for a body that is there already, or for one over the
 * limit, which gets its 413 instead. */

require_once __DIR__ . '/../_free_port.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;
use function Async\delay;

/* The statuses of the responses in $in. */
$statuses = fn(string $in): string => preg_match_all('~HTTP/1\.1 (\d+)~', $in, $m) ? implode(' ', $m[1]) : 'none';

/* What arrives within 300 ms. */
$within = function ($fp) use ($statuses): string {
    stream_set_timeout($fp, 0, 300000);

    return $statuses((string) fread($fp, 8192));
};

foreach ([false, true] as $streaming) {
    $port = tas_free_port();
    $server = new HttpServer((new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setBodyStreamingEnabled($streaming)
        ->setMaxBodySize(4 * 1024 * 1024));

    $server->addHttpHandler(function ($req, $res) use ($streaming) {
        $length = 0;

        if ($streaming) {
            while (($chunk = $req->readBody()) !== null) {
                $length += strlen($chunk);
            }
        } else {
            $length = strlen($req->getBody());
        }

        $res->setBody("got $length");
    });

    $client = spawn(function () use ($server, $port, $statuses, $within) {
        delay(50);
        $open = function (string $head) use ($port) {
            $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
            fwrite($fp, $head);

            return $fp;
        };
        $rest = function ($fp, string $body): string {
            fwrite($fp, $body);
            stream_set_timeout($fp, 2);
            preg_match('~got \d+~', (string) stream_get_contents($fp), $m);

            return $m[0] ?? 'nothing';
        };
        $expect = "Host: x\r\nConnection: close\r\nExpect: 100-Continue\r\n";
        $size = 2 * 1024 * 1024;

        $fp = $open("POST / HTTP/1.1\r\n{$expect}Content-Length: 5\r\n\r\n");
        echo 'sized: ', $within($fp), ', ', $rest($fp, 'hello'), "\n";

        $fp = $open("POST / HTTP/1.1\r\n{$expect}Content-Length: $size\r\n\r\n");
        echo 'large: ', $within($fp), ', ', $rest($fp, str_repeat('b', $size)), "\n";

        $fp = $open("POST / HTTP/1.1\r\n{$expect}Transfer-Encoding: chunked\r\n\r\n");
        echo 'chunked: ', $within($fp), ', ', $rest($fp, "5\r\nhello\r\n0\r\n\r\n"), "\n";

        $fp = $open("POST / HTTP/1.0\r\n{$expect}Content-Length: 5\r\n\r\n");
        echo 'HTTP/1.0: ', $within($fp), ', ', $rest($fp, 'hello'), "\n";

        $fp = $open("POST / HTTP/1.1\r\n{$expect}Content-Length: 5\r\n\r\nhello");
        echo 'body sent along: ', $within($fp), "\n";

        $fp = $open("GET / HTTP/1.1\r\n{$expect}\r\n");
        echo 'no body: ', $within($fp), "\n";

        $fp = $open("GET / HTTP/1.1\r\nHost: x\r\n\r\nPOST / HTTP/1.1\r\n{$expect}Content-Length: 5\r\n\r\n");
        delay(200);
        echo 'pipelined: ', $within($fp), ', ', $rest($fp, 'hello'), "\n";
        $server->stop();
    });

    echo $streaming ? "body streaming\n" : "buffered body\n";
    $server->start();
    await($client);
}
?>
--EXPECT--
buffered body
sized: 100, got 5
large: 100, got 2097152
chunked: 100, got 5
HTTP/1.0: none, got 5
body sent along: 200
no body: 200
pipelined: 200 100, got 5
body streaming
sized: 100, got 5
large: 100, got 2097152
chunked: 100, got 5
HTTP/1.0: none, got 5
body sent along: 200
no body: 200
pipelined: 200 100, got 5
