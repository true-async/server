--TEST--
HttpServer: a request read just after an uncaught exception has cancelled the handlers ends before start() returns
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The second request is in the socket when the exception cancels the scope of the handlers, and is
 * read before start() goes on. A cancelled scope counts as completed, so start() must wait for that
 * handler all the same: it works with the server. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

/* Another process, so that the cancellation does not touch it. */
$client = <<<'CODE'
    $open = static fn() => stream_socket_client("tcp://127.0.0.1:$argv[1]");
    [$first, $second] = [$open(), $open()];
    fwrite($first, "GET /first HTTP/1.1\r\nHost: x\r\n\r\n");
    usleep(150000);
    fwrite($second, "GET /second HTTP/1.1\r\nHost: x\r\n\r\n");
    sleep(2);
    CODE;

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
);

$server->addHttpHandler(static function ($request, $response): void {
    if ($request->getPath() === '/second') {
        try {
            delay(5000);
        } finally {
            delay(200);
            $response->setStatusCode(200)->setBody('late');
            echo "the second handler is over\n";
        }

        return;
    }

    spawn(static function (): void {
        delay(20);
        usleep(300000); // the second request comes meanwhile, and nothing reads it
        throw new RuntimeException('nobody catches it');
    });

    try {
        delay(5000);
    } finally {
        delay(300);
        echo "the first handler is over\n";
    }
});

spawn(static function () use ($client, $port): void {
    delay(50);
    $process = proc_open([PHP_BINARY, '-n', '-r', $client, (string) $port], [], $pipes);
    delay(10000);
});

$server->start();
echo "start() returned\n";
?>
--EXPECTF--
the second handler is over
the first handler is over
start() returned
%AFatal error: Uncaught RuntimeException: nobody catches it in %s:%d
Stack trace:
%A
