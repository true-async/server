--TEST--
HttpServer: a fatal error inside a Fiber of a handler fails that request alone
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* A Fiber runs in a coroutine of its own. The error ends the code that has started or resumed it, as without
 * coroutines: neither goes on, and no catch block sees it. */

require __DIR__ . '/_exit_status.inc';

function run_in_a_fiber(callable $fail, bool $is_suspended = false): void
{
    $fiber = new Fiber(static function () use ($fail, $is_suspended): void {
        if ($is_suspended) {
            Fiber::suspend();
        }

        $fail();
    });

    try {
        $fiber->start();

        if ($is_suspended) {
            $fiber->resume();
        }

        echo 'must not go on ';
    } catch (Throwable $e) {
        echo 'must not be caught ';
    }
}

$cases = [];

foreach (['memory_limit' => pass_memory_limit(...), 'compile error' => fail_to_compile(...)] as $name => $fail) {
    $cases[$name] = static fn() => serve(static fn() => run_in_a_fiber($fail), 'fail_and_go_on');
    $cases["$name after Fiber::suspend()"] = static fn() => serve(static fn() => run_in_a_fiber($fail, true), 'fail_and_go_on');
    $cases["$name in a Fiber of a Fiber"] = static fn() => serve(
        static fn() => run_in_a_fiber(static fn() => run_in_a_fiber($fail)),
        'fail_and_go_on',
    );
}

$cases['time limit'] = static fn() => serve(static fn() => run_in_a_fiber(static function (): void {
    set_time_limit(1);

    while (true);
}), 'fail_and_go_on');

run_cases($cases);
?>
--EXPECT--
memory_limit: 500 200, start() has returned, the script has ended; exit status 0, survived
memory_limit after Fiber::suspend(): 500 200, start() has returned, the script has ended; exit status 0, survived
memory_limit in a Fiber of a Fiber: 500 200, start() has returned, the script has ended; exit status 0, survived
compile error: 500 200, start() has returned, the script has ended; exit status 0, survived
compile error after Fiber::suspend(): 500 200, start() has returned, the script has ended; exit status 0, survived
compile error in a Fiber of a Fiber: 500 200, start() has returned, the script has ended; exit status 0, survived
time limit: 500 200, start() has returned, the script has ended; exit status 0, survived
