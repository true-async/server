--TEST--
StaticHandler: a path that cannot name a file goes to PHP under on_missing: Next; traversal, NUL and malformed encoding do not
--EXTENSIONS--
true_async_server
true_async
--FILE--
<?php
/* An empty segment or an encoded backslash is legal in a URL, and a route of the
 * application may have one: a namespaced class name, an URL passed as a path. No
 * file is served under such a path, so a mount that hands on what it does not
 * hold hands this on as well. The same mount without Next answers 400 as before,
 * and so do both mounts for what is malformed or climbs out of the root, a
 * backslash in place of the slash included. */

use TrueAsync\HttpServer;
use TrueAsync\HttpServerConfig;
use TrueAsync\StaticHandler;
use TrueAsync\StaticOnMissing;
use function Async\spawn;
use function Async\await;

require_once __DIR__ . '/../_free_port.inc';

$root = __DIR__ . '/tmp-029';
@mkdir($root, 0700, true);
file_put_contents("$root/a.txt", 'FILE');
register_shutdown_function(function () use ($root) {
    @unlink("$root/a.txt");
    @rmdir($root);
});

$port = tas_free_port();
$server = new HttpServer((new HttpServerConfig())->addListener('127.0.0.1', $port));
$server->addStaticHandler(new StaticHandler('/strict/', $root));
$server->addStaticHandler((new StaticHandler('/', $root))->setOnMissing(StaticOnMissing::NEXT));
$server->addHttpHandler(fn($req, $res) => $res->setBody('PHP ' . $req->getUri()));

$client = spawn(function () use ($server, $port) {
    usleep(50000);

    foreach ([
        '/a.txt', '/route//x', '/https://example.com/', '/App%5CModels%5cUser', '/route//a.txt',
        '/x//../a.txt', '/..%5Ca.txt', '/x%5C..%5C..%5Cetc', '/x//%2e%2e/y', '/x//.env',
        '/x//%00', '/x%5C%00', '/x//%zz', '/x//%5',
        '/strict//x', '/strict/x//y', '/strict/App%5CUser',
    ] as $target) {
        $fp = stream_socket_client("tcp://127.0.0.1:$port", $errno, $errstr, 2);
        fwrite($fp, "GET $target HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
        [$head, $body] = explode("\r\n\r\n", stream_get_contents($fp), 2);
        fclose($fp);
        echo $target, ': ', substr($head, 9, 3), ' ', $body, "\n";
    }

    $server->stop();
});

$server->start();
await($client);
?>
--EXPECT--
/a.txt: 200 FILE
/route//x: 200 PHP /route//x
/https://example.com/: 200 PHP /https://example.com/
/App%5CModels%5cUser: 200 PHP /App%5CModels%5cUser
/route//a.txt: 200 PHP /route//a.txt
/x//../a.txt: 400 Bad Request
/..%5Ca.txt: 400 Bad Request
/x%5C..%5C..%5Cetc: 400 Bad Request
/x//%2e%2e/y: 400 Bad Request
/x//.env: 400 Bad Request
/x//%00: 400 Bad Request
/x%5C%00: 400 Bad Request
/x//%zz: 400 Bad Request
/x//%5: 400 Bad Request
/strict//x: 404 Not Found
/strict/x//y: 400 Bad Request
/strict/App%5CUser: 400 Bad Request
