--TEST--
HttpServer: a request that waits for a file of require_once which then fails gets that file, not one of another request
--EXTENSIONS--
true_async_server
true_async
--INI--
opcache.enable=1
opcache.enable_cli=1
opcache.file_update_protection=0
--FILE--
<?php
/* Opcache remembers what a line of include_once has resolved. While the request waited, another one resolved its own
 * file at the same line, and the first one went on with that. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\delay;
use function Async\spawn;

$directory = sys_get_temp_dir() . '/async_server_205_' . getmypid();
mkdir($directory);

/* The first run fails, once it may go on. */
file_put_contents("$directory/first.php", <<<'PHP'
    <?php
    if (++$GLOBALS['runs'] === 1) {
        until(static fn() => $GLOBALS['is_first_open']);
        eval('syntax error');
    }

    if (true) {
        class First {}
    }

    return true;
    PHP);
file_put_contents("$directory/second.php", <<<'PHP'
    <?php
    until(static fn() => $GLOBALS['is_second_open']);

    if (true) {
        class Second {}
    }

    return true;
    PHP);

$runs = $asked = 0;
$is_first_open = $is_second_open = false;

serve(static function ($request, $response) use ($directory): void {
    $name = $GLOBALS['asked']++ % 2 === 0 ? 'First' : 'Second';

    try {
        require_once $directory . '/' . strtolower($name) . '.php';
        $response->setStatusCode(class_exists($name, false) ? 200 : 404);
    } catch (ParseError) {
        $response->setStatusCode(501);
    }
}, static function (int $port): void {
    $requests = [];

    /* Two requests run a file each, then two others wait for them. */
    for ($i = 1; $i <= 4; $i++) {
        $requests[] = spawn(static fn() => get($port, '/fail'));
        until(static fn() => $GLOBALS['asked'] === $i);
        delay(10);
    }

    $GLOBALS['is_first_open'] = true;
    until(static fn() => $requests[0]->isCompleted());
    delay(10);
    $GLOBALS['is_second_open'] = true;

    foreach ($requests as $request) {
        echo await($request), ' ';
    }
});

echo "\n";
array_map('unlink', glob("$directory/*"));
rmdir($directory);
?>
--EXPECT--
501 200 200 200 start() has returned, 
