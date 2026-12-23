--TEST--
HttpServer: who takes an exception that nobody catches in a coroutine of a handler
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* A scope made in the handler, then the server: set_exception_handler(), else the log. A scope around
 * start() is behind the server and gets nothing. The server goes on with each of them. */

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

serve('nobody', new Scope());

$around = new Scope();
$around->setExceptionHandler(static function (): void {
    echo "exception handler around start()\n";
});
$around->setChildScopeExceptionHandler(static function (): void {
    echo "child exception handler around start()\n";
});
serve('a scope around start()', $around);

set_exception_handler(static function (Throwable $exception): void {
    echo "set_exception_handler(): ", $exception->getMessage(), "\n";
});
serve('set_exception_handler()', new Scope());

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
--- a scope around start()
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
--- set_exception_handler() that throws
own scope: /own-scope
/own-scope: 200 ok
/plain: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: LogicException: thrown by the handler (in %s:%d) in %s on line %d

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: /plain (in %s:%d) in %s on line %d
/later: 200 ok
