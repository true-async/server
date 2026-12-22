--TEST--
HTTP/1: setWriteTimeout() bounds a client that stops reading a setBody() response, not one that reads for longer than the timeout
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!function_exists('proc_open')) die('skip needs proc_open');
?>
--FILE--
<?php
/* Write timeout 1 s. A client that takes 3 s over a body gets all of it, and
 * so does one that pipelined two requests, where the second response waits
 * behind the first one. A client that reads nothing is dropped after the
 * timeout as before: it stays for 4 s, and the connections are counted after
 * 2.5. */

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
    ->setReadTimeout(30)
    ->setWriteTimeout(1)
    ->setKeepAliveTimeout(30));

$server->addHttpHandler(function ($req, $res) {
    $res->setBody($req->getPath() === '/big' ? str_repeat('b', 24 * 1024 * 1024) : 'ok');
});

$client = spawn(function () use ($server, $port) {
    delay(100);
    $slow = spawn(fn() => h1_timed_client('tcp', $port, 'read', 3, '/big'));
    $two = spawn(fn() => h1_timed_client('tcp', $port, 'read-two', 3, '/big'));
    echo "slow reader: ", await($slow);
    echo "pipelined: ", await($two);

    $deaf = spawn(fn() => h1_timed_client('tcp', $port, 'deaf', 4, '/big'));
    delay(600);
    echo "reading nothing: ", $server->getTelemetry()['active_connections'], "\n";
    delay(1900);
    echo "after the write timeout: ", $server->getTelemetry()['active_connections'], "\n";
    await($deaf);
    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
slow reader: status=200 whole
pipelined: status=200 whole, status=200 whole
reading nothing: 1
after the write timeout: 0
