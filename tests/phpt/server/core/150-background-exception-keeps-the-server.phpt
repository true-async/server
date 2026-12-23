--TEST--
HttpServer: an exception nobody catches in a coroutine of a handler is logged, and the server goes on
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* /background has been answered when its coroutine throws; /running still waits then. With a scope
 * per request the exception cancels the handler of that request, without one it cancels nothing. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
require __DIR__ . '/_background_exception.inc';

function serve(bool $request_scope): void
{
    $port = tas_free_port();

    $server = new HttpServer(
        (new HttpServerConfig())
            ->addListener('127.0.0.1', $port)
            ->setReadTimeout(5)
            ->setWriteTimeout(5)
            ->setRequestScope($request_scope)
    );

    $server->addHttpHandler(static function ($request, $response): void {
        $path = $request->getPath();

        if ($path === '/background' || $path === '/running') {
            spawn(static function () use ($path): void {
                delay(100);
                throw new RuntimeException("thrown by\n$path");
            });
        }

        if ($path === '/running') {
            delay(300);
        }

        if ($path === '/in-flight') {
            delay(500);
        }

        $response->setBody('ok');
    });

    spawn(static function () use ($server, $port): void {
        delay(50);
        $in_flight = spawn(static fn() => request($port, '/in-flight'));
        delay(50);
        echo request($port, '/background'), "\n";
        echo await($in_flight), "\n";
        echo request($port, '/running'), "\n";
        echo request($port, '/later'), "\n";
        $server->stop();
    });

    $server->start();
    echo "start() returned\n";
}

serve(true);
echo "--- without a scope per request\n";
serve(false);
?>
--EXPECTF--
/background: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: thrown by /background (in %s150-background-exception-keeps-the-server.php:%d) in %s on line %d
/in-flight: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: thrown by /running (in %s150-background-exception-keeps-the-server.php:%d) in %s on line %d
/running: 500 Internal Server Error
/later: 200 ok
start() returned
--- without a scope per request
/background: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: thrown by /background (in %s150-background-exception-keeps-the-server.php:%d) in %s on line %d
/in-flight: 200 ok

Warning: [true-async-server] uncaught exception in a background coroutine: RuntimeException: thrown by /running (in %s150-background-exception-keeps-the-server.php:%d) in %s on line %d
/running: 200 ok
/later: 200 ok
start() returned
