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
]);
?>
--EXPECTF--
memory_limit outside the server: 500, ; exit status 255, survived
compile error outside the server: 500, ; exit status 255, survived
memory_limit in a scope of its own: ; exit status 255%S
compile error in a scope of its own: ; exit status 255%S
