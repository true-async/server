--TEST--
TLS over HTTP/1.1: a response sent for longer than the read and keep-alive timeouts arrives whole, however it is produced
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
/* Read timeout 2 s, keep-alive 1 s, and every body is read over 3 s, on a
 * reused connection and on a fresh one. A connection deadline running out
 * meanwhile would cut the file bodies and drop what write() and setBody() have
 * left in the TLS buffers. The last two are the request side of the same
 * deadline: an upload and a handler longer than the keep-alive timeout, and the
 * connection serves the request after them. */

require_once __DIR__ . '/_tls_skipif.inc';
require_once __DIR__ . '/../_free_port.inc';
require_once __DIR__ . '/../h1/_timed_client.inc';

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use function Async\spawn;
use function Async\await;
use function Async\delay;

$tmp = __DIR__ . '/tmp-022';
@mkdir($tmp, 0700, true);
register_shutdown_function(function () use ($tmp) {
    foreach (glob("$tmp/*") as $file) { @unlink($file); }
    @rmdir($tmp);
});

if (!tls_gen_cert("$tmp/key.pem", "$tmp/cert.pem")) {
    echo "cert generation failed\n";
    exit(1);
}

$size = 8 * 1024 * 1024;
file_put_contents("$tmp/big.bin", str_repeat('f', $size));

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())
    ->addListener('127.0.0.1', $port, true)
    ->setCertificate("$tmp/cert.pem")
    ->setPrivateKey("$tmp/key.pem")
    ->setReadTimeout(2)
    ->setWriteTimeout(10)
    ->setKeepAliveTimeout(1));

$server->addStaticHandler(new StaticHandler('/s/', $tmp));
$server->addHttpHandler(function ($req, $res) use ($tmp, $size) {
    switch ($req->getPath()) {
        case '/body':
            $res->setBody(str_repeat('b', $size));
            return;
        case '/file':
            $res->sendFile("$tmp/big.bin");
            return;
        case '/sleep':
            delay(2700);
            break;
        case '/writes':
            $res->setHeader('Content-Length', (string) $size);
            for ($i = 0; $i < 8; $i++) {
                $res->write(str_repeat('w', $size / 8));
            }
            $res->end();
            return;
    }

    $res->setBody('ok');
});

$client = spawn(function () use ($server, $port) {
    delay(100);
    $jobs = [];

    foreach (['/body', '/writes', '/file', '/s/big.bin'] as $path) {
        foreach (['read' => 'reused', 'fresh-read' => 'fresh'] as $mode => $label) {
            $jobs["$path $label"] = spawn(fn() => h1_timed_client('ssl', $port, $mode, 3, $path));
        }
    }

    $jobs['slow upload'] = spawn(fn() => h1_timed_client('ssl', $port, 'upload', 1.7));
    $jobs['slow handler'] = spawn(fn() => h1_timed_client('ssl', $port, 'get', 0, '/sleep'));

    foreach ($jobs as $name => $job) {
        echo "$name: ", await($job);
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
/body reused: status=200 whole
/body fresh: status=200 whole
/writes reused: status=200 whole
/writes fresh: status=200 whole
/file reused: status=200 whole
/file fresh: status=200 whole
/s/big.bin reused: status=200 whole
/s/big.bin fresh: status=200 whole
slow upload: status=200 sent=100000 next=200
slow handler: status=200 next=200
