--TEST--
HttpServer: a second fatal error of the same request does not leave the exit status of the first one
--EXTENSIONS--
true_async_server
true_async
session
--INI--
memory_limit=32M
session.use_cookies=0
session.cache_limiter=
--FILE--
<?php
/* session_destroy() swallows a fatal error in close() of the session handler, and the code goes on with
 * the status set to 255. The next fatal error found that status, not the one of the script. */

require __DIR__ . '/_exit_status.inc';

use function Async\await;
use function Async\spawn;

final class FailingSession extends SessionHandler
{
    public function open(string $path, string $name): bool { return true; }
    public function read(string $id): string { return ''; }
    public function write(string $id, string $data): bool { return true; }
    public function destroy(string $id): bool { return true; }
    public function close(): bool { fail_to_compile(); }
}

function swallow_a_fatal_error(): void
{
    session_set_save_handler(new FailingSession(), false);
    session_start();
    session_destroy();
    echo 'swallowed ';
}

run_cases([
    'then memory_limit' => static fn() => serve(static function (): void {
        swallow_a_fatal_error();
        pass_memory_limit();
    }, 'fail_and_go_on'),
    'then a compile error' => static fn() => serve(static function (): void {
        swallow_a_fatal_error();
        eval('class Again {}');
        eval('class Again {}');
    }, 'fail_and_go_on'),
    /* An error of the script itself stays, though the request fails after it. */
    'the first one in a coroutine of the script' => static fn() => serve(
        'pass_memory_limit',
        static function (int $port): void {
            await(spawn('swallow_a_fatal_error'));
            fail_and_go_on($port);
        },
    ),
    /* The coroutine of the fifth request gets the memory of the first one. */
    'the first one in another request' => static fn() => serve(static function ($request): void {
        $request->getQueryParam('swallow') ? swallow_a_fatal_error() : pass_memory_limit();
    }, static function (int $port): void {
        foreach (['/fail?swallow=1', '/', '/', '/', '/fail'] as $path) {
            echo get($port, $path), ' ';
        }
    }),
]);
?>
--EXPECT--
then memory_limit: swallowed 500 200, start() has returned, the script has ended; exit status 0, survived
then a compile error: swallowed 500 200, start() has returned, the script has ended; exit status 0, survived
the first one in a coroutine of the script: swallowed 500 200, start() has returned, the script has ended; exit status 255, survived
the first one in another request: swallowed 200 200 200 200 500 start() has returned, the script has ended; exit status 255, survived
