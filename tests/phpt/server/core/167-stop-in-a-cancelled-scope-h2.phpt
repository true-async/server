--TEST--
HttpServer: stop() in a cancelled scope around start(): HTTP/2 streams and event streams are cancelled after the timeout
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
ob_start();
(new ReflectionExtension('true_async_server'))->info();
if (!str_contains(ob_get_clean(), 'HTTP/2')) die('skip HTTP/2 not built');
?>
--INI--
async.shutdown_grace=3000
--FILE--
<?php
/* Two streams of one connection and an event stream over HTTP/1 began before the cancellation, another
 * stream after it. */

use Async\Scope;
use function Async\delay;

require __DIR__ . '/_drain.inc';
require __DIR__ . '/../h2/_h2_client.inc';

foreach ([true, false] as $request_scope) {
    echo $request_scope ? "with request scopes\n" : "without request scopes\n";
    $server = new DrainedServer(static function ($request, $response): void {
        if (str_ends_with($request->getPath(), 'events')) {
            $response->sseEvent('hello');
        }

        delay(60000);
    }, 1, $request_scope);
    $around = Scope::inherit();
    $server->start($around);
    $server->send('/h1/events');

    $client = new H2TestClient('127.0.0.1', $server->port);
    $client->sendRequest('GET', '/h2/request', 'x');
    $client->sendRequest('GET', '/h2/events', 'x');
    until(static fn() => count($server->log) === 3);
    $around->cancel();
    $client->sendRequest('GET', '/h2/after', 'x');
    until(static fn() => count($server->log) === 4);
    $server->stop();
    $around->cancel();
    ksort($server->log);
    $server->report();
    $client->close();
}
?>
--EXPECT--
with request scopes
  /h1/events: began, cancelled, finally
  /h2/after: began, cancelled, finally
  /h2/events: began, cancelled, finally
  /h2/request: began, cancelled, finally
  start() has returned, requests still running: 0
without request scopes
  /h1/events: began, cancelled, finally
  /h2/after: began, cancelled, finally
  /h2/events: began, cancelled, finally
  /h2/request: began, cancelled, finally
  start() has returned, requests still running: 0
