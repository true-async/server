--TEST--
HttpServer: a fatal error in a coroutine of one request leaves another request in flight and the workers of a pool alone, also while stop() drains them
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* As core/128, 130 and 131, but with a coroutine that belongs to the request: those have one that belongs to none. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\delay;
use function Async\spawn;

$kinds = [
    'memory_limit' => pass_memory_limit(...),
    'compile error' => fail_to_compile(...),
    'E_USER_ERROR' => static fn() => @trigger_error('failed', E_USER_ERROR),
];
$in_pool = static function ($config): void {
    $functions = __DIR__ . '/_exit_status.inc';
    $config->setWorkers(2)->setShutdownTimeout(10)->setBootloader(static function () use ($functions): void {
        require_once $functions;
    });
};
$until_served = static function (int $port): void {
    until(static fn() => @file_get_contents("http://127.0.0.1:$port/") === 'ok');
};
$cases = [];

foreach ($kinds as $name => $fail) {
    $cases["$name, another request in flight"] = static function () use ($fail): void {
        $has_begun = $has_failed = false;

        serve(static function ($request) use ($fail, &$has_begun, &$has_failed): void {
            if ($request->getQueryParam('wait')) {
                $has_begun = true;
                until(static function () use (&$has_failed): bool {
                    return $has_failed;
                });
                return;
            }

            spawn($fail);
            delay(60000);
        }, static function (int $port) use (&$has_begun, &$has_failed): void {
            $other = spawn(static fn() => get($port, '/fail?wait=1'));
            until(static function () use (&$has_begun): bool {
                return $has_begun;
            });
            echo get($port, '/fail'), ' ';
            $has_failed = true;
            echo await($other), ' ';
        });
    };
    $cases["$name, in a pool"] = static fn() => serve(static function () use ($fail): void {
        spawn($fail);
        delay(60000);
    }, static function (int $port) use ($until_served): void {
        $until_served($port);
        for ($i = 0; $i < 8; $i++) {
            echo get($port, '/fail'), ' ', get($port, '/'), $i < 7 ? ' ' : ', ';
        }
    }, $in_pool);
    $cases["$name, while stop() drains a pool"] = static function () use ($fail, $in_pool, $until_served): void {
        $answer = null;
        serve(static function () use ($fail): void {
            spawn(static function () use ($fail): void {
                delay(600);
                $fail();
            });
            delay(60000);
        }, static function (int $port) use (&$answer, $until_served): void {
            $until_served($port);
            $answer = spawn(static fn() => get($port, '/fail'));
            delay(200);
        }, $in_pool);
        echo await($answer), ' ';
    };
}

run_cases($cases);
?>
--EXPECT--
memory_limit, another request in flight: 500 200 start() has returned, the script has ended; exit status 0
memory_limit, in a pool: 500 200 500 200 500 200 500 200 500 200 500 200 500 200 500 200, start() has returned, the script has ended; exit status 0
memory_limit, while stop() drains a pool: start() has returned, 500 the script has ended; exit status 0
compile error, another request in flight: 500 200 start() has returned, the script has ended; exit status 0
compile error, in a pool: 500 200 500 200 500 200 500 200 500 200 500 200 500 200 500 200, start() has returned, the script has ended; exit status 0
compile error, while stop() drains a pool: start() has returned, 500 the script has ended; exit status 0
E_USER_ERROR, another request in flight: 500 200 start() has returned, the script has ended; exit status 0
E_USER_ERROR, in a pool: 500 200 500 200 500 200 500 200 500 200 500 200 500 200 500 200, start() has returned, the script has ended; exit status 0
E_USER_ERROR, while stop() drains a pool: start() has returned, 500 the script has ended; exit status 0
