--TEST--
HttpServer pool: memory exhausted in a worker coroutine of no request while the worker drains on stop() ends that worker with one fatal
--EXTENSIONS--
true_async_server
true_async
--INI--
memory_limit=32M
--FILE--
<?php
/* #439 items 1 and 2: stop() reaches the worker while a handler is parked; the
 * worker drains its scope with a grace window. A coroutine in a scope
 * of its own, so of no request, exhausts memory inside that window, and the
 * bailout leaves the worker's start(). The teardown after it
 * may not call PHP: a PHP call there under exhausted memory raises a second
 * fatal, which skips the rest of the teardown and the task's completion,
 * and the parent then waits for that worker forever. The handler the
 * stop() cancels is the next coroutine to run PHP, so the delayed memory error
 * is raised in it and its firewall logs it: that warning is allowed, in any
 * order with the parent's lines, and nothing else is. */
use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';
$port = tas_free_port();

$config = (new HttpServerConfig())
    ->addListener('127.0.0.1', $port)
    ->setWorkers(2)
    ->setShutdownTimeout(5)
    ->setBootloader(static function (): void {});

$server = new HttpServer($config);
$server->addHttpHandler(function ($req, $res) {
    if ($req->getPath() === '/slow') {
        $scope = new Scope();
        $scope->spawn(function () {
            delay(800);
            $a = [];
            for (;;) {
                $a[] = str_repeat('x', 1024);
            }
        });
        delay(2000);
    }

    $res->setBody('pong');
});

spawn(function () use ($server, $port) {
    for ($i = 0; $i < 50 && @file_get_contents("http://127.0.0.1:$port/") !== 'pong'; $i++) {
        delay(100);
    }

    echo "up\n";
    spawn(fn () => @file_get_contents("http://127.0.0.1:$port/slow"));
    delay(200);
    echo "stopping\n";
    $server->stop();
});

$server->start();
echo "start returned\n";
?>
--EXPECTREGEX--
^(?=.*\n\[true-async-server\] worker ended by a fatal error\n)up
stopping
\[true-async-server\] worker exited

Fatal error: Allowed memory size of 33554432 bytes exhausted [^\n]*
(?:(?:|Warning: \[true-async-server\] zend_bailout in h1 handler: [^\n]*Allowed memory size[^\n]*|\[true-async-server\] --- (?:end )?C backtrace[^\n]*|\/[^\n]*\]|\d+ +\S+ +0x[0-9a-f]+ [^\n]*|\[true-async-server\] worker ended by a fatal error)\n)*start returned(?:\n(?:|Warning: \[true-async-server\] zend_bailout in h1 handler: [^\n]*Allowed memory size[^\n]*|\[true-async-server\] --- (?:end )?C backtrace[^\n]*|\/[^\n]*\]|\d+ +\S+ +0x[0-9a-f]+ [^\n]*|\[true-async-server\] worker ended by a fatal error))*$
