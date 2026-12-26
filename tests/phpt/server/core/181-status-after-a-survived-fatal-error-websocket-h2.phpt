--TEST--
HttpServer: a fatal error that the server has survived does not set the exit status: WebSocket over HTTP/2
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!class_exists('TrueAsync\WebSocket')) die('skip WebSocket not built');
ob_start();
(new ReflectionExtension('true_async_server'))->info();
if (!str_contains(ob_get_clean(), 'HTTP/2')) die('skip HTTP/2 not built');
?>
--INI--
memory_limit=32M
--FILE--
<?php
require __DIR__ . '/_exit_status.inc';
require __DIR__ . '/../h2/_h2_client.inc';

function fail_after_a_message(callable $fail): void
{
    serve(static fn() => null, static function (int $port): void {
        $client = new H2TestClient('127.0.0.1', $port, 30);
        $stream = $client->sendRequest('CONNECT', '/', 'x', [':protocol' => 'websocket'], null, false);
        /* The end of the stream comes after the handler. */
        [$status, $body] = $client->collectResponse($stream);
        echo $status, str_contains($body, 'hello') ? ' hello ' : ' no message ';
        $client->close();
        echo get($port, '/'), ', ';
    }, prepare: static function ($server) use ($fail): void {
        $server->addWebSocketHandler(static function ($socket) use ($fail): void {
            $socket->send('hello');
            $fail();
        });
    });
}

run_cases([
    'memory_limit' => static fn() => fail_after_a_message('pass_memory_limit'),
    'compile error' => static fn() => fail_after_a_message('fail_to_compile'),
]);
?>
--EXPECT--
memory_limit: 200 hello 200, start() has returned, the script has ended; exit status 0, survived
compile error: 200 hello 200, start() has returned, the script has ended; exit status 0, survived
