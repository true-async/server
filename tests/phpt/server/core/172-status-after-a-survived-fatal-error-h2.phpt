--TEST--
HttpServer: a fatal error that the server has survived does not set the exit status: HTTP/2
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
ob_start();
(new ReflectionExtension('true_async_server'))->info();
if (!str_contains(ob_get_clean(), 'HTTP/2')) die('skip HTTP/2 not built');
?>
--INI--
memory_limit=32M
--FILE--
<?php
/* Two streams of one connection. */

require __DIR__ . '/_exit_status.inc';
require __DIR__ . '/../h2/_h2_client.inc';

function fail_and_go_on_h2(int $port): void
{
    $client = new H2TestClient('127.0.0.1', $port, 30);

    foreach (['/fail', '/'] as $path) {
        $stream = $client->sendRequest('GET', $path, 'x');
        echo $client->collectResponse($stream)[0], ' ';
    }

    $client->close();
}

run_cases([
    'memory_limit' => static fn() => serve('pass_memory_limit', 'fail_and_go_on_h2'),
    'compile error' => static fn() => serve('fail_to_compile', 'fail_and_go_on_h2'),
]);
?>
--EXPECT--
memory_limit: 500 200 start() has returned, the script has ended; exit status 0, survived
compile error: 500 200 start() has returned, the script has ended; exit status 0, survived
