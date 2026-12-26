--TEST--
HttpServer: a server sent to another thread and never taken gives back what its handlers hold, also when the transfer fails
--EXTENSIONS--
true_async_server
true_async
--SKIPIF--
<?php
if (!PHP_ZTS) die('skip ZTS required');
?>
--FILE--
<?php
/* A FutureState that travels in a handler tells its Future when the copy in
 * transit is gone. The copy of the server was never released, so whoever waited
 * for that Future waited for ever. */

use Async\Future;
use Async\FutureState;
use Async\ThreadChannel;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use function Async\await;
use function Async\timeout;

function report(string $case, Future $future): void
{
    try {
        await($future, timeout(10000));
        echo "$case: resolved\n";
    } catch (Async\OperationCanceledException $e) {
        echo "$case: nobody told\n";
    } catch (Throwable $e) {
        echo "$case: ", $e->getMessage(), "\n";
    }
}

function server_with(FutureState $state): HttpServer
{
    $config = (new HttpServerConfig())->addListener('127.0.0.1', 21000);
    $server = new HttpServer($config);
    /* Also captures the server and its config: each has to be freed once. */
    $server->addHttpHandler(function ($req, $res) use ($state, $server, $config) {});
    $server->addStaticHandler(new StaticHandler('/s/', __DIR__));

    return $server;
}

$state = new FutureState();
$future = new Future($state);
$channel = new ThreadChannel(1);
$channel->send(server_with($state));
unset($channel);
report('never taken', $future);

/* HTTP/2 handlers are copied after the HTTP/1 one, which a resource stops. */
$state = new FutureState();
$future = new Future($state);
$server = server_with($state);
$resource = fopen(__FILE__, 'r');
$server->addHttp2Handler(function ($req, $res) use ($resource) {});
$channel = new ThreadChannel(1);

try {
    $channel->send($server);
} catch (Throwable $e) {
    echo $e->getMessage(), "\n";
}

report('failed transfer', $future);
echo "Done\n";
?>
--EXPECT--
never taken: The FutureState given to another thread was dropped without being completed
Cannot transfer a resource between threads
failed transfer: The FutureState given to another thread was dropped without being completed
Done
