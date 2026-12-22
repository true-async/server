--TEST--
HttpServer: stop() right after a cancellation of start()
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The cancellation wakes start(), and stop() comes before start() has run: the event it waited for
 * was freed already. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\await;
use function Async\delay;
use function Async\graceful_shutdown;
use function Async\spawn;

require __DIR__ . '/../_free_port.inc';

function serve(): array
{
    $server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', tas_free_port()));
    $server->addHttpHandler(static fn($request, $response) => $response->setBody('ok'));
    $start = spawn(static fn() => $server->start());
    delay(50);

    return [$server, $start];
}

[$server, $start] = serve();
$start->cancel();
$server->stop();

try {
    await($start);
} catch (Async\AsyncCancellation) {
}

var_dump($server->isRunning());

[$server, $start] = serve();
graceful_shutdown();
$server->stop();
echo "end\n";
?>
--EXPECT--
bool(false)
end
