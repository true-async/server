--TEST--
TLS over HTTP/1.1: the write timeout frees the connection of a client that stops reading while the client is still there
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
/* The ciphertext on its way belongs to the TLS session, so the connection lives
 * until that write completes, and the server has to end it: a write that waits
 * for the client instead completes when the client leaves. Each client stays
 * for 30 s, takes nothing, and has the server to itself. */

require_once __DIR__ . '/_tls_skipif.inc';
require_once __DIR__ . '/../_free_port.inc';

use TrueAsync\HttpException;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use function Async\await;
use function Async\delay;
use function Async\spawn;

$tmp = __DIR__ . '/tmp-025r8';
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
    ->setReadTimeout(60)
    ->setWriteTimeout(1)
    ->setKeepAliveTimeout(60));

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
            } catch (HttpException) {
            }
            return;
    }

    $res->setBody('ok');
});

$connections = fn(): int => $server->getTelemetry()['active_connections'];
/* Seconds until the server has $count connections, or false after 15. */
$until = function (int $count) use ($connections): float|false {
    $start = microtime(true);

    while ($connections() !== $count) {
        if (microtime(true) - $start > 15) {
            return false;
        }

        delay(20);
    }

    return microtime(true) - $start;
};

$client = spawn(function () use ($server, $port, $until) {
    delay(100);

    foreach (['/body', '/writes', '/file', '/s/big.bin'] as $path) {
        $deaf = proc_open([PHP_BINARY, '-n', __DIR__ . '/../h1/_timed_client.inc', 'ssl', (string) $port, 'deaf', '30', $path],
            [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);

        if ($until(1) === false) {
            echo "$path: the client did not connect\n";
        } elseif ($until(0) !== false) {
            echo "$path: freed\n";
        } else {
            proc_terminate($deaf);
            $after = $until(0);
            echo "$path: kept, ", $after === false ? 'also' : sprintf('freed %.2f s', $after), " after the client left\n";
        }

        proc_terminate($deaf);
        array_map('fclose', $pipes);
        proc_close($deaf);
        $until(0);
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
/body: freed
/writes: freed
/file: freed
/s/big.bin: freed
