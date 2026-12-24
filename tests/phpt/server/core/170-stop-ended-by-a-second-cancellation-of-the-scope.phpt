--TEST--
HttpServer: a scope around start() that let it go on and is then cancelled with asNotSafely() ends the wait of stop(), not the cleanup of the handlers
--EXTENSIONS--
true_async_server
true_async
--INI--
async.shutdown_grace=30000
--FILE--
<?php
/* The second cancellation reaches start() and the handler that was let go on. The handler waits in its
 * finally block for a coroutine it starts there, which must not be taken for one left over. The timeout is
 * longer than the test may take. */

use Async\Scope;
use function Async\await;
use function Async\delay;
use function Async\spawn;

require __DIR__ . '/_drain.inc';

$go = false;
$server = new DrainedServer(static function ($request, $response, $note) use (&$go): void {
    try {
        delay(600000);
    } finally {
        await(spawn(static function () use ($note, &$go): void {
            $note('cleanup');
            until(static function () use (&$go): bool { return $go; });
            $note('cleanup is over');
        }));
    }
}, 600);

$around = Scope::inherit();
$server->start($around);
$server->send('/before');
$around->cancel();
$server->send('/after');
$server->stop();
$around->asNotSafely()->cancel();
until(static fn() => in_array('cleanup', $server->log['/before'], true)
    && in_array('cleanup', $server->log['/after'], true));
delay(20);
$go = true;
$server->report();
?>
--EXPECT--
  /before: began, cleanup, cleanup is over, cancelled, finally
  /after: began, cleanup, cleanup is over, cancelled, finally
  start() has returned, requests still running: 0
