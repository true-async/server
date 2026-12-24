--TEST--
HttpServer: the same server starts again after a stop() in a cancelled scope around start()
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=3000
--FILE--
<?php
/* First in the cancelled scope itself, by the coroutine that has just stopped it, then in a new one. */

use Async\Scope;
use function Async\delay;

require __DIR__ . '/_drain.inc';

$server = new DrainedServer(static function ($request, $response): void {
    if ($request->getPath() !== '/quick') {
        delay(60000);
    }

    $response->setBody('quick');
}, 1);

$again = false;
$around = Scope::inherit();
$start = $around->spawn(static function () use ($server, &$again): void {
    $server->server->start();
    $server->running_at_return = $server->running();
    until(static function () use (&$again): bool { return $again; });
    $server->server->start();
    $server->running_at_return = $server->running();
});
until(static fn() => $server->server->isRunning());

$cycle = static function (Scope $around) use ($server): void {
    $client = $server->send('/quick');
    until(static fn() => $server->running() === 0);
    echo '  ', strtok(fgets($client), "\r\n"), "\n";
    $server->send('/long');
    $server->stop();
    $around->cancel();
    $server->report();
    $server->log = [];
    $server->running_at_return = null;
};

echo "the first run\n";
$cycle($around);

echo "again in the cancelled scope\n";
$again = true;
until(static fn() => $server->server->isRunning());
$cycle($around);

echo "again in another scope\n";
$server->start($around = Scope::inherit());
$cycle($around);
?>
--EXPECT--
the first run
  HTTP/1.1 200 OK
  /quick: began, ended, finally
  /long: began, cancelled, finally
  start() has returned, requests still running: 0
again in the cancelled scope
  HTTP/1.1 200 OK
  /quick: began, ended, finally
  /long: began, cancelled, finally
  start() has returned, requests still running: 0
again in another scope
  HTTP/1.1 200 OK
  /quick: began, ended, finally
  /long: began, cancelled, finally
  start() has returned, requests still running: 0
