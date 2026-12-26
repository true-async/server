--TEST--
HttpServer: set_time_limit() in a handler limits that request, not whoever runs when the time is over
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The limit is one timer of the thread. The request wakes up well after it: macOS may deliver the signal late. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\delay;
use function Async\spawn;

function compute(float $seconds): void
{
    $end = hrtime(true) + (int) ($seconds * 1e9);

    while (hrtime(true) < $end);
}

/* The first request sets a limit of a second and calls $then. */
function serve_with_a_limit(callable $then, callable $client): void
{
    $is_set = false;
    serve(static function ($request) use ($then, &$is_set): void {
        if ($request->getQueryParam('other')) {
            /* It lets the others run, and is what runs most of the time. */
            for ($i = 0; $i < 130; $i++) {
                compute(0.02);
                delay(1);
            }

            return;
        }

        set_time_limit(1);
        $is_set = true;
        $then();
    }, static function (int $port) use ($client, &$is_set): void {
        $limited = spawn(static fn() => get($port, '/fail'));
        until(static function () use (&$is_set): bool {
            return $is_set;
        });
        $client($port, $limited);
        echo ', next ', get($port, '/'), ', ';
    });
}

$print = static function (int $port, $limited): void {
    echo await($limited);
};
$loop = static function (): void {
    while (true);
};

run_cases([
    'another request runs' => static fn() => serve_with_a_limit(
        static fn() => delay(2500),
        static function (int $port, $limited): void {
            echo 'the other one ', get($port, '/fail?other=1'), ', this one ', await($limited);
        },
    ),
    'a coroutine of the script runs' => static function () use ($print): void {
        $script = spawn(static function (): void {
            for ($i = 0; $i < 130; $i++) {
                compute(0.02);
                delay(1);
            }

            echo 'the script goes on, ';
        });
        serve_with_a_limit(static fn() => delay(2500), static function (int $port, $limited) use ($print, $script): void {
            await($script);
            $print($port, $limited);
        });
    },
    'the request has ended' => static fn() => serve_with_a_limit(
        static fn() => null,
        static function (int $port, $limited): void {
            echo await($limited), ', a later one ', get($port, '/fail?other=1');
        },
    ),
    'a loop in a Fiber of the request' => static fn() => serve_with_a_limit(
        static fn() => (new Fiber($loop))->start(),
        $print,
    ),
    'a loop in a coroutine of the request' => static fn() => serve_with_a_limit(
        static fn() => await(spawn($loop)),
        $print,
    ),
]);
?>
--EXPECT--
another request runs: the other one 200, this one 500, next 200, start() has returned, the script has ended; exit status 0, survived
a coroutine of the script runs: the script goes on, 500, next 200, start() has returned, the script has ended; exit status 0, survived
the request has ended: 200, a later one 200, next 200, start() has returned, the script has ended; exit status 0
a loop in a Fiber of the request: 500, next 200, start() has returned, the script has ended; exit status 0, survived
a loop in a coroutine of the request: 500, next 200, start() has returned, the script has ended; exit status 0
