--TEST--
HttpServer: the time limit after memory_limit, and a fatal error in a Fiber, over HTTP/2 and WebSocket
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
memory_limit=256M
--FILE--
<?php
/* usort() goes on after the first error, and the time limit passes in it: a bailout ends the handler then. */

require __DIR__ . '/_exit_status.inc';
require __DIR__ . '/../h2/_h2_client.inc';
require __DIR__ . '/../../websocket/_ws_client.inc';

$fail = [
    'memory_limit and the time limit' => static function (): void {
        $numbers = range(1, 1000000);
        $begin = hrtime(true);
        set_time_limit(1);
        usort($numbers, static function (int $a, int $b) use ($begin): int {
            while (hrtime(true) - $begin < 970_000_000);
            str_repeat('x', 300 * 1024 * 1024);

            return $a <=> $b;
        });
    },
    'compile error in a Fiber' => static fn() => (new Fiber('fail_to_compile'))->start(),
];
$with_websocket_handler = static fn(callable $fail) => static function ($server) use ($fail): void {
    $server->addWebSocketHandler(static function ($socket) use ($fail): void {
        $socket->send('hello');
        $fail();
    });
};
$protocols = [
    'HTTP/2' => static fn(callable $fail) => serve($fail, static function (int $port): void {
        $client = new H2TestClient('127.0.0.1', $port, 30);

        foreach (['/fail', '/'] as $path) {
            $stream = $client->sendRequest('GET', $path, 'x');
            echo $client->collectResponse($stream)[0], ' ';
        }

        $client->close();
    }),
    'WebSocket' => static fn(callable $fail) => serve(static fn() => null, static function (int $port): void {
        $client = ws_open($port);
        echo str_contains(stream_get_contents($client) . ws_buffer($client), 'hello') ? 'hello ' : 'no message ';
        echo get($port, '/'), ' ';
    }, prepare: $with_websocket_handler($fail)),
    'WebSocket over HTTP/2' => static fn(callable $fail) => serve(static fn() => null, static function (int $port): void {
        $client = new H2TestClient('127.0.0.1', $port, 30);
        $stream = $client->sendRequest('CONNECT', '/', 'x', [':protocol' => 'websocket'], null, false);
        [$status, $body] = $client->collectResponse($stream);
        echo $status, str_contains($body, 'hello') ? ' hello ' : ' no message ';
        $client->close();
        echo get($port, '/'), ' ';
    }, prepare: $with_websocket_handler($fail)),
];
$cases = [];

foreach ($protocols as $protocol => $serve) {
    foreach ($fail as $name => $function) {
        $cases["$protocol, $name"] = static fn() => $serve($function);
    }
}

run_cases($cases);
?>
--EXPECT--
HTTP/2, memory_limit and the time limit: 500 200 start() has returned, the script has ended; exit status 0, survived
HTTP/2, compile error in a Fiber: 500 200 start() has returned, the script has ended; exit status 0, survived
WebSocket, memory_limit and the time limit: hello 200 start() has returned, the script has ended; exit status 0, survived
WebSocket, compile error in a Fiber: hello 200 start() has returned, the script has ended; exit status 0, survived
WebSocket over HTTP/2, memory_limit and the time limit: 200 hello 200 start() has returned, the script has ended; exit status 0, survived
WebSocket over HTTP/2, compile error in a Fiber: 200 hello 200 start() has returned, the script has ended; exit status 0, survived
