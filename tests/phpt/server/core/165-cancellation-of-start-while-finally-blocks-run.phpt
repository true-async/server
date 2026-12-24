--TEST--
HttpServer: a cancellation of start() does not cut off the finally blocks it waits for
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=30000
--FILE--
<?php
/* The timeout is over and the handler is in its finally block, which waits. What cancels start() then,
 * itself or by the scope around it, leaves the handler its async.shutdown_grace. */

use Async\Scope;
use function Async\delay;

require __DIR__ . '/_drain.inc';

$scenarios = [
    'start() cancelled' => static fn($server, $around) => $server->start->cancel(),
    'start() cancelled twice' => static function ($server, $around): void {
        $server->start->cancel();
        delay(20);
        $server->start->cancel();
    },
    'the scope around start() cancelled' => static fn($server, $around) => $around->cancel(),
    'the scope around start() disposed' => static fn($server, $around) => $around->dispose(),
];

foreach ($scenarios as $title => $cancel) {
    echo $title, "\n";
    $go = false;
    $server = new DrainedServer(static function ($request, $response, $note) use (&$go): void {
        try {
            delay(60000);
        } finally {
            $note('waits in finally');
            until(static function () use (&$go): bool { return $go; });
            $note('has waited');
        }
    }, 1);
    $around = new Scope();
    $server->start($around);
    $server->send('/request');
    $server->stop();
    until(static fn() => in_array('waits in finally', $server->log['/request'], true));
    $cancel($server, $around);
    delay(20);
    $go = true;
    $server->report();
}
?>
--EXPECT--
start() cancelled
  /request: began, waits in finally, has waited, cancelled, finally
  start() has returned, requests still running: 0
start() cancelled twice
  /request: began, waits in finally, has waited, cancelled, finally
  start() has returned, requests still running: 0
the scope around start() cancelled
  /request: began, waits in finally, has waited, cancelled, finally
  start() has returned, requests still running: 0
the scope around start() disposed
  /request: began, waits in finally, has waited, cancelled, finally
  start() has returned, requests still running: 0
