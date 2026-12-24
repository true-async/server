--TEST--
HttpServer: a cancelled scope around start() that lets it go on takes no request's shutdown timeout, and none is waited out for nothing
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=1
--FILE--
<?php
/* The requests end by themselves once the scope is cancelled. A grace of 1 ms shows that they are not
 * yet taken for cancelled ones; the timeout is longer than the test may take. A connection without a
 * request stays open beside them. */

use Async\Scope;
use function Async\delay;

require __DIR__ . '/_drain.inc';

foreach (['after stop()', 'before stop()'] as $when) {
    foreach ([true, false] as $request_scope) {
        echo "cancel() $when", $request_scope ? "\n" : ", without request scopes\n";
        $go = false;
        $server = new DrainedServer(static function ($request, $response) use (&$go): void {
            if ($request->getPath() !== '/idle') {
                until(static function () use (&$go): bool { return $go; });
            }

            $response->setBody('done');
        }, 600, $request_scope);
        $around = Scope::inherit();
        $server->start($around);

        $server->send('/idle');
        until(static fn() => $server->running() === 0);
        $clients = [$server->send('/1'), $server->send('/2')];

        if ($when === 'before stop()') {
            $around->cancel();
            $clients[] = $server->send('/3');
            $server->stop();
        } else {
            $server->stop();
            $around->cancel();
        }

        delay(50);
        $go = true;
        $server->report();

        foreach ($clients as $client) {
            echo '  ', strtok(stream_get_contents($client), "\r\n"), "\n";
        }
    }
}
?>
--EXPECT--
cancel() after stop()
  /idle: began, ended, finally
  /1: began, ended, finally
  /2: began, ended, finally
  start() has returned, requests still running: 0
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
cancel() after stop(), without request scopes
  /idle: began, ended, finally
  /1: began, ended, finally
  /2: began, ended, finally
  start() has returned, requests still running: 0
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
cancel() before stop()
  /idle: began, ended, finally
  /1: began, ended, finally
  /2: began, ended, finally
  /3: began, ended, finally
  start() has returned, requests still running: 0
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
cancel() before stop(), without request scopes
  /idle: began, ended, finally
  /1: began, ended, finally
  /2: began, ended, finally
  /3: began, ended, finally
  start() has returned, requests still running: 0
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
  HTTP/1.1 200 OK
