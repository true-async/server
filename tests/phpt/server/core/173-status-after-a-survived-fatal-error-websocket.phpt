--TEST--
HttpServer: a fatal error that the server has survived does not set the exit status: WebSocket
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!class_exists('TrueAsync\WebSocket')) die('skip WebSocket not built');
?>
--INI--
memory_limit=32M
--FILE--
<?php
require __DIR__ . '/_exit_status.inc';
require __DIR__ . '/../../websocket/_ws_client.inc';

function fail_after_a_message(callable $fail): void
{
    serve(static fn() => null, static function (int $port): void {
        $client = ws_open($port);
        /* The end of the connection comes after the handler. */
        echo str_contains(stream_get_contents($client) . ws_buffer($client), 'hello') ? 'hello ' : 'no message ';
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
memory_limit: hello 200, start() has returned, the script has ended; exit status 0, survived
compile error: hello 200, start() has returned, the script has ended; exit status 0, survived
