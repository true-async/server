--TEST--
TLS over HTTP/1.1: a handler that answers before its streamed body ends leaves the connection usable
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
require __DIR__ . '/_tls_skipif.inc';
tls_skipif(['proc_open' => true, 'openssl_cli' => true, 'php_ssl' => true]);
?>
--FILE--
<?php
/* h1/088 over TLS, where a state machine of its own feeds the parser. */

require_once __DIR__ . '/_tls_skipif.inc';
require_once __DIR__ . '/../_free_port.inc';
require_once __DIR__ . '/../h1/_timed_client.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;
use function Async\await;
use function Async\delay;

$tmp = __DIR__ . '/tmp-024';
@mkdir($tmp, 0700, true);
register_shutdown_function(function () use ($tmp) {
    foreach (glob("$tmp/*") as $file) { @unlink($file); }
    @rmdir($tmp);
});

if (!tls_gen_cert("$tmp/key.pem", "$tmp/cert.pem")) {
    echo "cert generation failed\n";
    exit(1);
}

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port, true)
    ->setCertificate("$tmp/cert.pem")
    ->setPrivateKey("$tmp/key.pem")
    ->setBodyStreamingEnabled(true)
    ->setMaxBodySize(3 * 1024 * 1024));

$server->addHttpHandler(fn($req, $res) => $res->setBody('early'));

$client = spawn(function () use ($server, $port) {
    delay(50);

    foreach (['/early', '/early+leave', '/early+broken'] as $path) {
        echo "$path: ", h1_timed_client('ssl', $port, 'answered', 0, $path);
    }

    delay(100);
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
connections left: 0
