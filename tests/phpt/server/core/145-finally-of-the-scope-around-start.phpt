--TEST--
HttpServer: the finally() handler of the scope start() was called in runs while the server object lives on
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
use Async\Scope;
use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use function Async\delay;

require __DIR__ . '/../_free_port.inc';

$server = new HttpServer(
    (new HttpServerConfig())
        ->addListener('127.0.0.1', tas_free_port())
        ->setReadTimeout(5)
        ->setWriteTimeout(5)
);
$server->addHttpHandler(static function ($request, $response): void {
    $response->setStatusCode(200);
});

$scope = new Scope();
$scope->finally(static function (): void {
    echo "cleanup\n";
});
$scope->spawn(static function () use ($server): void {
    try {
        $server->start();
    } finally {
        echo "start() is over\n";
    }
});
delay(50);
$scope->dispose();
delay(200);
echo "the server object is alive\n";
?>
--EXPECT--
start() is over
cleanup
the server object is alive
