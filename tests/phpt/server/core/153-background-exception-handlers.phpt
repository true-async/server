--TEST--
HttpServer: who takes an exception that nobody catches in a coroutine of a handler
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The nearest wins: a scope made in the handler, a scope around start(), set_exception_handler(), the
 * log. The server goes on with each of them. */

use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
require __DIR__ . '/_background_exception.inc';

function serve(string $title, Scope $around): void
{
    echo "--- $title\n";
    $port = tas_free_port();

    $server = new HttpServer(
        (new HttpServerConfig())
            ->addListener('127.0.0.1', $port)
            ->setReadTimeout(5)
            ->setWriteTimeout(5)
    );

    $server->addHttpHandler(static function ($request, $response): void {
        $path = $request->getPath();
        $throw = static function () use ($path): void {
            delay(20);
            throw new RuntimeException($path);
        };

        if ($path === '/own-scope') {
            $scope = Scope::inherit();
            $scope->setExceptionHandler(static function ($scope, $coroutine, $exception): void {
                echo "own scope: ", $exception->getMessage(), "\n";
            });
            $scope->spawn($throw);
            delay(100);
        }

        if ($path === '/plain') {
            spawn($throw);
        }

        $response->setBody('ok');
    });

    $start = $around->spawn(static fn() => $server->start());
    delay(50);

    echo request($port, '/own-scope'), "\n";
    echo request($port, '/plain'), "\n";
    delay(100);
    echo request($port, '/later'), "\n";

    $server->stop();
    await($start);
}

$say = static fn(string $who) => static function ($scope, $coroutine, $exception) use ($who): void {
    echo "$who: ", $exception->getMessage(), "\n";
};

/* A finally() handler is no exception handler. */
$with_finally = new Scope();
$with_finally->finally(static function (): void {});
serve('nobody', $with_finally);

set_exception_handler(static function (Throwable $exception): void {
    echo "set_exception_handler(): ", $exception->getMessage(), "\n";
});
serve('set_exception_handler()', new Scope());

$outer = new Scope();
$outer->setExceptionHandler($say('outer scope'));
serve('the scope around the scope around start()', Scope::inherit($outer));

$around = Scope::inherit($outer);
$around->setChildScopeExceptionHandler($say('scope around start()'));
serve('the scope around start()', $around);

set_exception_handler(static function (Throwable $exception): void {
    throw new LogicException('thrown by the handler');
});
serve('set_exception_handler() that throws', new Scope());
?>
--EXPECTF--
--- nobody
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: /plain (in %s:%d) in %s on line %d
/later: 200 ok
--- set_exception_handler()
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok
set_exception_handler(): /plain
/later: 200 ok
--- the scope around the scope around start()
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok
outer scope: /plain
/later: 200 ok
--- the scope around start()
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok
scope around start(): /plain
/later: 200 ok
--- set_exception_handler() that throws
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: LogicException: thrown by the handler (in %s:%d) in %s on line %d

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: /plain (in %s:%d) in %s on line %d
/later: 200 ok
