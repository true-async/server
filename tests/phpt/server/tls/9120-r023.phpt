--TEST--
TLS over HTTP/1.1: a client that stops reading is dropped after the write timeout, and one that leaves mid-file gives its connection back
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
/* No connection deadline runs while a response is sent, so the write timeout
 * (1 s here) is what ends a client that takes nothing: the handler parked in
 * write() gets an HttpException, and the connection is closed for all four ways
 * to produce a body. A client that closes while a file body waits for the
 * socket has to end the transfer too, or the connection is never freed.
 *
 * The clients stay for 4 s; the count of connections is taken after 3. */

require_once __DIR__ . '/_tls_skipif.inc';
require_once __DIR__ . '/../_free_port.inc';
require_once __DIR__ . '/../h1/_timed_client.inc';

use TrueAsync\HttpException;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use function Async\spawn;
use function Async\await;
use function Async\delay;

$tmp = __DIR__ . '/tmp-023r12';
@mkdir($tmp, 0700, true);
register_shutdown_function(function () use ($tmp) {
    foreach (glob("$tmp/*") as $file) { @unlink($file); }
    @rmdir($tmp);
});

if (!tls_gen_cert("$tmp/key.pem", "$tmp/cert.pem")) {
    echo "cert generation failed\n";
    exit(1);
}

$size = 24 * 1024 * 1024;
file_put_contents("$tmp/big.bin", str_repeat('f', $size));

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port, true)
    ->setCertificate("$tmp/cert.pem")
    ->setPrivateKey("$tmp/key.pem")
    ->setReadTimeout(30)
    ->setWriteTimeout(1)
    ->setKeepAliveTimeout(30));

$server->addStaticHandler(new StaticHandler('/s/', $tmp));
$server->addHttpHandler(function ($req, $res) use ($tmp, $size) {
    switch ($req->getPath()) {
        case '/body':
            $res->setBody(str_repeat('b', $size));
            return;
        case '/file':
            $res->sendFile("$tmp/big.bin");
            return;
        case '/writes':
            try {
                for ($i = 0; $i < 24; $i++) {
                    $res->write(str_repeat('w', $size / 24));
                }
                echo "write: finished\n";
            } catch (HttpException $e) {
                echo "write: HttpException\n";
            }
            return;
    }

    $res->setBody('ok');
});

$connections = fn(): int => $server->getTelemetry()['active_connections'];

$client = spawn(function () use ($server, $port, $connections) {
    delay(100);
    $clients = [];

    foreach (['/body', '/writes', '/file', '/s/big.bin'] as $path) {
        $clients[] = spawn(fn() => h1_timed_client('ssl', $port, 'deaf', 4, $path));
    }

    delay(800);
    echo "reading nothing: ", $connections(), "\n";
    delay(2200);
    echo "after the write timeout: ", $connections(), "\n";

    foreach ($clients as $process) {
        echo await($process);
    }

    foreach (['/file', '/s/big.bin'] as $path) {
        h1_timed_client('ssl', $port, 'leave', 0, $path);
    }

    delay(300);
    echo "after two clients left: ", $connections(), "\n";
    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
reading nothing: 4
write: HttpException
after the write timeout: 0
after two clients left: 0
