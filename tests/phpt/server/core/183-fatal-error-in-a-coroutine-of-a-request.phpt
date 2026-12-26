--TEST--
HttpServer: a fatal error in a coroutine that a handler has started ends that coroutine with an Error, and no other request
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* It is an uncaught exception of the request then: whoever awaits the coroutine gets it, or the request fails. */

require __DIR__ . '/_exit_status.inc';

use Async\TaskGroup;
use function Async\await;
use function Async\delay;
use function Async\iterate;
use function Async\spawn;

$cases = [];

foreach (['memory_limit' => pass_memory_limit(...), 'compile error' => fail_to_compile(...)] as $name => $fail) {
    $cases["$name, nobody awaits it"] = static fn() => serve(static function () use ($fail): void {
        spawn($fail);
        delay(60000);
        echo 'must not go on ';
    }, 'fail_and_go_on');
    $cases["$name, await() throws it"] = static fn() => serve(static function () use ($fail): void {
        try {
            await(spawn($fail));
        } catch (Error $e) {
            echo 'caught ', strtok($e->getMessage(), ' '), ', ';
        }
    }, 'fail_and_go_on');
    $cases["$name, in a TaskGroup"] = static fn() => serve(static function () use ($fail): void {
        $group = new TaskGroup();
        $group->spawn($fail);
        await($group->all());
        echo 'must not go on ';
    }, 'fail_and_go_on');
    $cases["$name, in iterate()"] = static fn() => serve(static function () use ($fail): void {
        iterate([1], $fail);
        echo 'must not go on ';
    }, 'fail_and_go_on');
    /* The answer has gone out by then. */
    $cases["$name, after the handler"] = static function () use ($fail): void {
        $is_told = false;
        set_exception_handler(static function (Throwable $e) use (&$is_told): void {
            $is_told = true;
            echo 'set_exception_handler() gets ', $e::class, ', ';
        });
        serve(static function () use ($fail): void {
            spawn(static function () use ($fail): void {
                delay(20);
                $fail();
            });
        }, static function (int $port) use (&$is_told): void {
            fail_and_go_on($port);
            until(static function () use (&$is_told): bool {
                return $is_told;
            });
            echo get($port, '/'), ', ';
        });
    };
}

run_cases($cases);
?>
--EXPECT--
memory_limit, nobody awaits it: 500 200, start() has returned, the script has ended; exit status 0
memory_limit, await() throws it: caught Allowed, 200 200, start() has returned, the script has ended; exit status 0
memory_limit, in a TaskGroup: 500 200, start() has returned, the script has ended; exit status 0
memory_limit, in iterate(): 500 200, start() has returned, the script has ended; exit status 0
memory_limit, after the handler: 200 200, set_exception_handler() gets Error, 200, start() has returned, the script has ended; exit status 0
compile error, nobody awaits it: 500 200, start() has returned, the script has ended; exit status 0
compile error, await() throws it: caught Cannot, 200 200, start() has returned, the script has ended; exit status 0
compile error, in a TaskGroup: 500 200, start() has returned, the script has ended; exit status 0
compile error, in iterate(): 500 200, start() has returned, the script has ended; exit status 0
compile error, after the handler: 200 200, set_exception_handler() gets Error, 200, start() has returned, the script has ended; exit status 0
