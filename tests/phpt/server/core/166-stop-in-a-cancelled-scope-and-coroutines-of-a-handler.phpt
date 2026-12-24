--TEST--
HttpServer: stop() in a cancelled scope around start(): coroutines a handler has started, and a handler that catches its cancellation
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=3000
--FILE--
<?php
/* The coroutines get the cancellation as the handler does, whether they began before the scope was
 * cancelled or after it. A handler that catches its cancellation is waited for. */

use Async\Scope;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/_drain.inc';

foreach ([true, false] as $request_scope) {
    echo $request_scope ? "with request scopes\n" : "without request scopes\n";
    $cancelled = false;
    $scopes = [];
    $server = null;
    $server = new DrainedServer(static function ($request) use (&$cancelled, &$scopes, &$server): void {
        $path = $request->getPath();

        if ($path === '/catches') {
            try {
                delay(60000);
            } catch (Async\AsyncCancellation) {
                delay(5);
                $server->note($path, 'caught');
            }

            return;
        }

        $background = static function (string $when) use ($path, &$scopes, &$server): void {
            spawn(static fn() => $server->run("$path, spawn() $when", static fn() => delay(60000)));
            $scopes[] = $scope = Scope::inherit();
            $scope->spawn(static fn() => $server->run("$path, inherit() $when", static fn() => delay(60000)));
        };

        $background('before');
        until(static function () use (&$cancelled): bool { return $cancelled; });
        $background('after');

        if ($path === '/leaves') {
            return;
        }

        delay(60000);
    }, 1, $request_scope);

    $around = Scope::inherit();
    $server->start($around);
    $server->send('/stays');
    $server->send('/leaves');
    $server->send('/catches');
    until(static fn() => count($server->log) === 7);
    $around->cancel();
    $cancelled = true;
    until(static fn() => count($server->log) === 11);
    $server->stop();
    ksort($server->log);
    $server->report();
}
?>
--EXPECT--
with request scopes
  /catches: began, caught, ended, finally
  /leaves: began, ended, finally
  /leaves, inherit() after: began, cancelled, finally
  /leaves, inherit() before: began, cancelled, finally
  /leaves, spawn() after: began, cancelled, finally
  /leaves, spawn() before: began, cancelled, finally
  /stays: began, cancelled, finally
  /stays, inherit() after: began, cancelled, finally
  /stays, inherit() before: began, cancelled, finally
  /stays, spawn() after: began, cancelled, finally
  /stays, spawn() before: began, cancelled, finally
  start() has returned, requests still running: 0
without request scopes
  /catches: began, caught, ended, finally
  /leaves: began, ended, finally
  /leaves, inherit() after: began, cancelled, finally
  /leaves, inherit() before: began, cancelled, finally
  /leaves, spawn() after: began, cancelled, finally
  /leaves, spawn() before: began, cancelled, finally
  /stays: began, cancelled, finally
  /stays, inherit() after: began, cancelled, finally
  /stays, inherit() before: began, cancelled, finally
  /stays, spawn() after: began, cancelled, finally
  /stays, spawn() before: began, cancelled, finally
  start() has returned, requests still running: 0
