--TEST--
HttpServer: a request that a fatal error has ended gives its place in an Async\Pool back
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* No finally block runs then, so nobody releases the object. With as many such requests as the pool has places every
 * later request waited for ever. */

use Async\Pool;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/_exit_status.inc';

/* The object is an argument of a running call as well: error_get_last() has the backtrace. */
function query(object $connection, callable $fail): void
{
    $fail($connection);
}

function fail_with(callable $fail): void
{
    $pool = new Pool(factory: static fn() => new ArrayObject(), max: 2);

    serve(static function () use ($fail, $pool): void {
        $connection = $pool->acquire(5000);

        try {
            query($connection, static fn($connection) => $fail($connection, $pool));
        } finally {
            $pool->release($connection);
        }
    }, static function (int $port) use ($pool): void {
        for ($i = 0; $i < 4; $i++) {
            echo get($port, '/fail'), ' ';
        }

        until(static fn() => $pool->activeCount() === 0);
        echo $pool->idleCount(), ' idle, ';
    });
}

/* Nothing else is reported after the error then, which would take the place of its backtrace. */
function fail_in_a_coroutine_that_the_request_awaits(): void
{
    $pool = new Pool(factory: static fn() => new ArrayObject(), max: 1);

    serve(static function () use ($pool): void {
        try {
            await(spawn(static function () use ($pool): void {
                query($pool->acquire(5000), static fn($connection) => trigger_error('mine', E_USER_ERROR));
            }));
        } catch (Error $e) {
            echo $e->getMessage(), ' ';
        }
    }, static function (int $port) use ($pool): void {
        echo get($port, '/fail'), ' ', get($port, '/fail'), ' ', $pool->activeCount(), ' in use, ';
    });
}

run_cases([
    'memory_limit' => static fn() => fail_with(static fn() => pass_memory_limit()),
    'time limit' => static fn() => fail_with(static function (): void {
        set_time_limit(1);

        while (true);
    }),
    'E_USER_ERROR' => static fn() => fail_with(static fn() => trigger_error('mine', E_USER_ERROR)),
    'compile error' => static fn() => fail_with(static fn() => fail_to_compile()),
    'another coroutine releases it' => static fn() => fail_with(static function (object $connection, Pool $pool): void {
        /* It is not taken from that one. */
        spawn(static function () use ($connection, $pool): void {
            delay(20);
            $pool->release($connection);
        });
        trigger_error('mine', E_USER_ERROR);
    }),
    'in a coroutine that the request awaits' => 'fail_in_a_coroutine_that_the_request_awaits',
]);
?>
--EXPECTF--
memory_limit: 500 500 500 500 0 idle, start() has returned, the script has ended; exit status 0, survived
time limit: 500 500 500 500 0 idle, start() has returned, the script has ended; exit status 0, survived
E_USER_ERROR: 500 500 500 500 0 idle, start() has returned, the script has ended; exit status 0, survived
compile error: 500 500 500 500 0 idle, start() has returned, the script has ended; exit status 0, survived
another coroutine releases it: 500 500 500 500 2 idle, start() has returned, the script has ended; exit status 0, survived
in a coroutine that the request awaits: mine 200 mine 200 0 in use, start() has returned, the script has ended; exit status 0
