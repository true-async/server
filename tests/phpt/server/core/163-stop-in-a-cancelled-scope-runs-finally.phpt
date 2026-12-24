--TEST--
HttpServer: a request that outlasts the shutdown timeout is cancelled, also when a scope around start() that lets it go on was cancelled
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=3000
--FILE--
<?php
/* A scope made by Scope::inherit() lets its coroutines go on when it is cancelled, start() and the
 * handlers among them. No request may be dropped for that: each gets its cancellation after the
 * timeout and runs its finally block, and start() returns after that. */

use Async\Scope;
use function Async\delay;

require __DIR__ . '/_drain.inc';

function run(string $title, callable $scenario): void
{
    foreach ([true, false] as $request_scope) {
        echo $title, $request_scope ? "\n" : ", without request scopes\n";
        $server = new DrainedServer(static fn() => delay(60000), 1, $request_scope);
        $around = Scope::inherit();
        $server->start($around);
        $scenario($server, $around);
        $server->report();
    }
}

run('cancel() after stop()', static function (DrainedServer $server, Scope $around): void {
    $server->send('/1');
    $server->send('/2');
    $server->stop();
    $around->cancel();
});

run('cancel() before stop()', static function (DrainedServer $server, Scope $around): void {
    $server->send('/before');
    $around->cancel();
    $server->send('/after');
    $server->stop();
});

run('cancel() between two requests', static function (DrainedServer $server, Scope $around): void {
    $around->cancel();
    $server->send('/after');
    $server->stop();
});

run('cancel() three times', static function (DrainedServer $server, Scope $around): void {
    $server->send('/before');
    $around->cancel();
    $around->cancel();
    $server->send('/after');
    $server->stop();
    $around->cancel();
});

run('cancel() before stop(), asNotSafely() after it', static function (DrainedServer $server, Scope $around): void {
    $server->send('/before');
    $around->cancel();
    $server->send('/after');
    $server->stop();
    $around->asNotSafely();
});

run('dispose()', static function (DrainedServer $server, Scope $around): void {
    $server->send('/1');
    $server->stop();
    $around->dispose();
});

run('disposeSafely()', static function (DrainedServer $server, Scope $around): void {
    $server->send('/1');
    $server->stop();
    $around->disposeSafely();
});
?>
--EXPECT--
cancel() after stop()
  /1: began, cancelled, finally
  /2: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() after stop(), without request scopes
  /1: began, cancelled, finally
  /2: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() before stop()
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() before stop(), without request scopes
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() between two requests
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() between two requests, without request scopes
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() three times
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() three times, without request scopes
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() before stop(), asNotSafely() after it
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
cancel() before stop(), asNotSafely() after it, without request scopes
  /before: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
dispose()
  /1: began, cancelled, finally
  start() has returned, requests still running: 0
dispose(), without request scopes
  /1: began, cancelled, finally
  start() has returned, requests still running: 0
disposeSafely()
  /1: began, cancelled, finally
  start() has returned, requests still running: 0
disposeSafely(), without request scopes
  /1: began, cancelled, finally
  start() has returned, requests still running: 0
