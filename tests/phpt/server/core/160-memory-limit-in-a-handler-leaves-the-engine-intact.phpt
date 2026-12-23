--TEST--
HttpServer: a handler past memory_limit leaves the cycle collector and generators working, and is reported
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
display_errors=0
log_errors=0
--FILE--
<?php
/* The engine reports the error through a bailout that it catches itself. That
 * bailout protects the cycle collector and marks the request as unclean, both
 * for good: the collector never ran again in the worker, every generator
 * leaked its frame, and the finally blocks of unfinished ones were skipped.
 * The line of the server went to the user's error handler, which in a
 * framework throws, and with display_errors and log_errors off nothing told
 * why the request got its 500. */
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
$finished = 0;
$seen = 0;

set_error_handler(function (int $type, string $message) use (&$seen) {
    $seen++;
    throw new ErrorException($message);
});

$server->addHttpHandler(function ($req, $res) use (&$finished) {
    if ($req->getPath() === '/hungry') {
        $data = str_repeat('x', 40 * 1024 * 1024);
        $res->setBody('unreachable ' . strlen($data));
        return;
    }

    for ($i = 0; $i < 100; $i++) {
        $generator = (function () use (&$finished) {
            try {
                yield 1;
                yield 2;
            } finally {
                $finished++;
            }
        })();
        $generator->current();
        unset($generator);
    }

    $res->setBody((string) memory_get_usage());
});

spawn(function () use ($server, $port, &$finished, &$seen) {
    $get = function (string $path) use ($port): string {
        $context = stream_context_create(['http' => ['ignore_errors' => true]]);
        return file_get_contents("http://127.0.0.1:$port$path", false, $context);
    };

    for ($i = 0; $i < 10; $i++) {
        $get('/');
    }

    $lines = [$get('/hungry')];
    $lines[] = 'collector protected: ' . var_export(gc_status()['protected'], true);
    $lines[] = "seen by the error handler: $seen";

    $finished = 0;
    $before = (int) $get('/');

    for ($i = 0; $i < 20; $i++) {
        $after = (int) $get('/');
    }

    $lines[] = "generators finished: $finished";
    $lines[] = 'memory grew: ' . var_export($after - $before > 20 * 1024, true);
    $server->stop();
    echo implode("\n", $lines), "\n";
});

$server->start();
?>
--EXPECTF--
%A[true-async-server] zend_bailout in h1 handler: %s GET /hungry — Allowed memory size of 33554432 bytes exhausted%s
%AInternal Server Error
collector protected: false
seen by the error handler: 0
generators finished: 2100
memory grew: false
