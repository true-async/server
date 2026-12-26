--TEST--
HttpServer: start() answers false for a failed bootloader also when the pool is closed before it gets its tasks
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* The workers run the bootloader as soon as the pool exists, while start() still
 * copies the server for each of them. A big capture makes that copy slower than
 * the bootloader, so the pool is closed when start() submits its tasks. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;

require_once __DIR__ . '/../_free_port.inc';

$big = [];
for ($i = 0; $i < 200000; $i++) {
    $big[] = [$i];
}

foreach ([
    'exception' => static function (): void { throw new \LogicException('boot failed!'); },
    'fatal error' => static function (): void { eval('class T {} class T {}'); },
    'exit' => static function (): void { exit(3); },
] as $name => $bootloader) {
    $server = new HttpServer((new HttpServerConfig())
        ->addListener('127.0.0.1', tas_free_port())
        ->setWorkers(2)
        ->setBootloader($bootloader));
    $server->addHttpHandler(function ($req, $res) use ($big) {
        $res->setBody('never served');
    });

    echo "== $name\n";
    var_dump($server->start());
}
?>
--EXPECTF--
== exception
%A[true-async-server] worker did not start: LogicException: boot failed!
bool(false)
== fatal error
%A[true-async-server] worker did not start: Async\ThreadTransferException: Cannot redeclare class T%A
bool(false)
== exit
%A[true-async-server] worker did not start: Async\ThreadTransferException: ThreadPool worker terminated via exit()
bool(false)
