--TEST--
HttpServer: thousands of exceptions nobody catches in coroutines of handlers take no memory
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* Every second request still runs when its coroutine throws, so its scope is cancelled with a
 * coroutine in it. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

$port = tas_free_port();
$taken = 0;

set_exception_handler(static function (Throwable $exception) use (&$taken): void {
    $taken++;
});

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', $port)
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
);

$server->addHttpHandler(static function ($request, $response): void {
    spawn(static function (): void {
        throw new RuntimeException(str_repeat('x', 1000));
    });

    if ($request->getPath() === '/running') {
        delay(1000);
    }

    $response->setBody('ok');
});

spawn(static function () use ($server, $port, &$taken): void {
    delay(50);
    $client = stream_socket_client("tcp://127.0.0.1:$port");
    stream_set_timeout($client, 10);
    $statuses = [];

    $send = static function (int $requests) use ($client, &$statuses): void {
        for ($i = 0; $i < $requests; $i++) {
            $path = $i % 2 === 0 ? '/answered' : '/running';
            fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\n\r\n");
            $status = substr((string) fgets($client), 9, 3);
            $length = 0;

            while (($line = rtrim((string) fgets($client))) !== '') {
                if (stripos($line, 'content-length:') === 0) {
                    $length = (int) substr($line, 15);
                }
            }

            fread($client, $length);
            $statuses["$path $status"] = true;
        }
    };

    $send(1000);
    gc_collect_cycles();
    $before = memory_get_usage();
    $send(3000);
    gc_collect_cycles();
    $grown = memory_get_usage() - $before;

    echo implode(', ', array_keys($statuses)), "\n";
    echo "taken: $taken\n";
    echo $grown < 65536 ? "the memory is flat\n" : "the memory has grown by $grown bytes\n";
    $server->stop();
});

$server->start();
echo "start() returned\n";
?>
--EXPECT--
/answered 200, /running 500
taken: 4000
the memory is flat
start() returned
