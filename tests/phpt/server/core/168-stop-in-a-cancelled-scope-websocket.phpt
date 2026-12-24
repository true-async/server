--TEST--
HttpServer: stop() in a cancelled scope around start(): WebSocket handlers are cancelled after the timeout
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!class_exists('TrueAsync\WebSocket')) die('skip WebSocket not built');
?>
--INI--
async.shutdown_grace=3000
--FILE--
<?php
/* One handler has a coroutine of its own that sends, as a chat or a ticker does. */

use Async\Scope;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/_drain.inc';
require __DIR__ . '/../../websocket/_ws_client.inc';

$server = new DrainedServer(static fn() => null, 1);
$server->server->addWebSocketHandler(static function ($socket, $request) use ($server): void {
    $path = $request->getPath();
    $server->run($path, static function () use ($server, $socket, $path): void {
        if ($path === '/ticker') {
            spawn(static fn() => $server->run('/ticker, sender', static function () use ($socket): void {
                while (true) {
                    $socket->send('tick');
                    delay(50);
                }
            }));
        }

        delay(60000);
    });
});

$around = Scope::inherit();
$server->start($around);
$ticker = ws_open($server->port, '/ticker');
until(static fn() => count($server->log) === 2);
$around->cancel();
$after = ws_open($server->port, '/after');
until(static fn() => count($server->log) === 3);
$server->stop();
$server->report();
?>
--EXPECT--
  /ticker: began, cancelled, finally
  /ticker, sender: began, cancelled, finally
  /after: began, cancelled, finally
  start() has returned, requests still running: 0
