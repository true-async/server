--TEST--
HttpServer: a fatal error that the server has survived does not set the exit status: during stop()
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
require __DIR__ . '/_exit_status.inc';

use function Async\delay;
use function Async\spawn;

/* Calls stop() while the handler waits. */
function stop_during_a_request(callable $handler, int $timeout): void
{
    $state = (object) ['began' => false, 'stopped' => false, 'answer' => null];

    serve(static function () use ($state, $handler): void {
        $state->began = true;
        $handler($state);
    }, static function (int $port, $server) use ($state): void {
        spawn(static function () use ($port, $state): void {
            $state->answer = get($port, '/fail');
        });
        until(static fn() => $state->began);
        $server->stop();
        $state->stopped = true;
    }, static fn($config) => $config->setShutdownTimeout($timeout));

    until(static fn() => $state->answer !== null);
    echo "$state->answer, ";
}

run_cases([
    'within the timeout' => static fn() => stop_during_a_request(static function (object $state): void {
        until(static fn() => $state->stopped);
        pass_memory_limit();
    }, 30),
    'in the finally block after it' => static fn() => stop_during_a_request(static function (): void {
        try {
            delay(60000);
        } finally {
            pass_memory_limit();
        }
    }, 1),
]);
?>
--EXPECT--
within the timeout: start() has returned, 500, the script has ended; exit status 0, survived
in the finally block after it: start() has returned, 500, the script has ended; exit status 0, survived
