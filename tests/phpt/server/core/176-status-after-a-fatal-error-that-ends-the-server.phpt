--TEST--
HttpServer: a fatal error that ends the server ends the script with 255, also after one that it has survived
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* Such an error ends the handler that waits as well. The server must not take that for an error of the
 * handler, one it has survived. */

require __DIR__ . '/_exit_status.inc';

use Async\Scope;
use function Async\delay;
use function Async\spawn;

function fail_beside_a_handler(callable $fail): void
{
    $began = false;

    serve(static function ($request) use (&$began): void {
        if ($request->getQueryParam('wait')) {
            $began = true;
            delay(60000);
        }

        pass_memory_limit();
    }, static function (int $port) use (&$began, $fail): void {
        echo get($port, '/fail'), ', ';
        spawn(static fn() => get($port, '/fail?wait=1'));
        until(static function () use (&$began): bool {
            return $began;
        });
        $fail();
    });
}

run_cases([
    'memory_limit outside the server' => static fn() => fail_beside_a_handler('pass_memory_limit'),
    'compile error outside the server' => static fn() => fail_beside_a_handler('fail_to_compile'),
    'memory_limit in a scope of its own' => static fn() => serve(static function (): void {
        $scope = new Scope();
        $scope->spawn('pass_memory_limit');
        delay(60000);
    }, static fn(int $port) => get($port, '/fail')),
    'compile error in a scope of its own' => static fn() => serve(static function (): void {
        $scope = new Scope();
        $scope->spawn('fail_to_compile');
        delay(60000);
    }, static fn(int $port) => get($port, '/fail')),
    /* The time limit passes while usort() goes on after the first error. If it passes before that on a
     * busy machine, the server survives it, and the status is 0. */
    'memory_limit and the time limit in one handler' => static function (): void {
        ini_set('memory_limit', '256M');
        serve(static function (): void {
            $numbers = range(1, 1000000);
            $begin = hrtime(true);
            set_time_limit(1);
            usort($numbers, static function (int $a, int $b) use ($begin): int {
                while (hrtime(true) - $begin < 970_000_000);
                str_repeat('x', 300 * 1024 * 1024);

                return $a <=> $b;
            });
        }, 'fail_and_go_on');
    },
]);
?>
--EXPECTF--
memory_limit outside the server: 500, ; exit status 255, survived
compile error outside the server: 500, ; exit status 255, survived
memory_limit in a scope of its own: ; exit status 255%S
compile error in a scope of its own: ; exit status 255%S
memory_limit and the time limit in one handler: %r(; exit status 255|500 200, start\(\) has returned, the script has ended; exit status 0)%r%S
