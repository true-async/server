--TEST--
HTTP/1: the keep-alive timeout covers the idle wait only, and the read timeout the receiving of a request, on a reused connection too
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!function_exists('proc_open')) die('skip needs proc_open');
?>
--FILE--
<?php
/* Read timeout 3 s, keep-alive 1 s. An upload, a handler and a response that
 * each take longer than the keep-alive timeout finish on a reused connection.
 * The connection serves the request after the first two; how much of a slow
 * response the kernel still holds when the server is done with it is not known
 * here, so nothing is asked of the connection after that one.
 *
 * The limits still hold where they belong: an idle connection goes after the
 * keep-alive timeout, and a head that drips or a body that stops goes after
 * the read timeout, however many bytes keep coming. The sweep that closes them
 * runs every half second, so the bounds are wide. The TLS side is tls/022. */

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
    ->setReadTimeout(3)
    ->setWriteTimeout(10)
    ->setKeepAliveTimeout(1));

$server->addHttpHandler(function ($req, $res) {
    switch ($req->getPath()) {
        case '/sleep':
            delay(2200);
            break;
        case '/big':
            $res->setBody(str_repeat('b', 16 * 1024 * 1024));
            return;
    }

    $res->setBody('ok');
});

$run = fn(string $name, ...$args) => spawn(function () use ($name, $port, $args) {
    return [$name, trim(h1_timed_client('tcp', $port, ...$args))];
});

$between = function (string $line, float $low, float $high): string {
    return preg_match('~^closed after ([\d.]+)$~', $line, $m) && $m[1] >= $low && $m[1] <= $high
        ? 'closed in time' : $line;
};

$client = spawn(function () use ($server, $run, $between) {
    delay(100);
    $jobs = [
        $run('slow upload', 'upload', 2.2),
        $run('slow handler', 'get', 0, '/sleep'),
        $run('slow reader', 'read', 2.2, '/big'),
        $run('idle', 'idle'),
        $run('dripping head', 'drip'),
        $run('stalled body', 'stall'),
        $run('dripping head, fresh', 'fresh-drip'),
    ];

    foreach ($jobs as $job) {
        [$name, $line] = await($job);
        echo "$name: ", match (true) {
            $name === 'idle' => $between($line, 0.9, 2.5),
            str_contains($name, 'dripping'), $name === 'stalled body' => $between($line, 2.5, 5.5),
            default => $line,
        }, "\n";
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
slow upload: status=200 sent=100000 next=200
slow handler: status=200 next=200
slow reader: status=200 whole
idle: closed in time
dripping head: closed in time
stalled body: closed in time
dripping head, fresh: closed in time
