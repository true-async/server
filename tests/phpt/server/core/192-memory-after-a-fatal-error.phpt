--TEST--
HttpServer: a request that the time limit or E_USER_ERROR has ended keeps no memory
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* As one that memory_limit has ended. Without that a few of them fill memory_limit for all requests to come. */

require __DIR__ . '/_exit_status.inc';

function serve_and_measure(callable $fail, int $count): void
{
    serve(static function () use ($fail): void {
        $data = str_repeat('x', 3 * 1024 * 1024);
        $object = new ArrayObject([$data . 'y']);
        $fail();
    }, static function (int $port) use ($count): void {
        get($port, '/');
        $before = memory_get_usage();

        for ($i = 0; $i < $count; $i++) {
            echo get($port, '/fail'), ' ';
        }

        echo get($port, '/'), memory_get_usage() - $before < 1024 * 1024 ? '' : ' memory is kept', ', ';
    });
}

run_cases([
    'memory_limit' => static fn() => serve_and_measure('pass_memory_limit', 3),
    'time limit' => static fn() => serve_and_measure(static function (): void {
        set_time_limit(1);

        while (true);
    }, 2),
    'time limit in a Fiber' => static fn() => serve_and_measure(static function (): void {
        (new Fiber(static function (): void {
            $data = str_repeat('x', 3 * 1024 * 1024);
            set_time_limit(1);

            while (true);
        }))->start();
    }, 2),
    'E_USER_ERROR' => static fn() => serve_and_measure(static fn() => trigger_error('mine', E_USER_ERROR), 3),
]);
?>
--EXPECT--
memory_limit: 500 500 500 200, start() has returned, the script has ended; exit status 0, survived
time limit: 500 500 200, start() has returned, the script has ended; exit status 0, survived
time limit in a Fiber: 500 500 200, start() has returned, the script has ended; exit status 0, survived
E_USER_ERROR: 500 500 500 200, start() has returned, the script has ended; exit status 0, survived
