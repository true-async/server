--TEST--
HttpServer: set_exception_handler() waits for two background exceptions at once, and the first call ends last
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The handler is an internal function of the server: each call has its own place for the return value. */

require __DIR__ . '/_exit_status.inc';

use function Async\spawn;

function overlap(callable $end): void
{
    $state = (object) ['begun' => 0, 'ended' => 0];
    set_exception_handler(static function (Throwable $exception) use ($state, $end): void {
        $first = ++$state->begun === 1;
        until(static fn() => $first ? $state->ended === 1 : $state->begun === 2);
        echo $first ? 'first' : 'second', ' call ends, ';
        $state->ended++;

        if ($first) {
            $end();
        }
    });
    serve(static function (): void {
        spawn(static fn() => throw new RuntimeException('in the background'));
    }, static function (int $port) use ($state): void {
        get($port, '/fail');
        get($port, '/fail');
        until(static fn() => $state->ended === 2);
    });
}

run_cases([
    'returns' => static fn() => overlap(static fn() => null),
    'throws' => static fn() => overlap(static fn() => throw new LogicException('of the handler')),
    'exits' => static fn() => overlap(static fn() => exit(3)),
]);
?>
--EXPECT--
returns: second call ends, first call ends, start() has returned, the script has ended; exit status 0
throws: second call ends, first call ends, start() has returned, the script has ended; exit status 0
exits: second call ends, first call ends, start() has returned, the script has ended; exit status 3
