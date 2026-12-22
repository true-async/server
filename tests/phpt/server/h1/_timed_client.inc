<?php
/* HTTP/1.1 client whose sends and reads are spread over time, for the timeout
 * tests. h1_timed_client() runs this file as a child process, so neither the
 * pacing nor a TLS handshake shares the server's thread, and returns the one
 * line it prints.
 *
 * Every mode but "fresh-*" first completes a GET /warm on the connection, so
 * that what follows runs on a reused one.
 *
 *   upload    a POST whose body takes argv[4] seconds to send
 *   get       GET argv[5]
 *   read      GET argv[5], the body read evenly over argv[4] seconds
 *   idle      sends nothing more, waits for the server to close
 *   drip      a request head sent a byte at a time, never finished
 *   stall     a POST whose body stops halfway
 *   read-two  the same twice, both requests sent in one write, argv[4] seconds
 *             for each body
 *   deaf      GET argv[5], nothing read for argv[4] seconds
 *   leave     GET argv[5], closed after the first bytes
 *
 *   answered  a chunked POST of 1 MiB whose answer is read after the first piece;
 *             the rest follows, with a GET /warm in the same write as its end.
 *             Prints the statuses of all responses. argv[5] "PATH+leave" closes
 *             instead of the rest, "PATH+broken" ends the body with a bad chunk,
 *             "PATH+long" sends 4 MiB
 *
 * upload and get follow up with a GET /warm on the same connection and report
 * its status as next=, or "closed". */

function h1_timed_client(string $scheme, int $port, string $mode, float $seconds = 0, string $path = '/'): string
{
    $proc = proc_open([PHP_BINARY, '-n', __FILE__, $scheme, (string) $port, $mode, (string) $seconds, $path],
        [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);
    $out = stream_get_contents($pipes[1]) . stream_get_contents($pipes[2]);
    fclose($pipes[1]);
    fclose($pipes[2]);
    proc_close($proc);

    return $out;
}

if (realpath($_SERVER['argv'][0] ?? '') !== __FILE__) {
    return;
}

[, $scheme, $port, $mode, $seconds, $path] = $argv;
$seconds = (float) $seconds;

$ctx = stream_context_create(['ssl' => ['verify_peer' => false, 'verify_peer_name' => false]]);
$c = stream_socket_client("$scheme://127.0.0.1:$port", $errno, $errstr, 4, STREAM_CLIENT_CONNECT, $ctx);

if ($c === false) {
    echo "connect failed: $errstr\n";
    exit(1);
}

stream_set_timeout($c, 12);
$buffered = '';

/* Reads one response; $pace is called with the count of body bytes so far.
 * Returns [status, declared length, body bytes received]. */
$response = function (?callable $pace = null) use ($c, &$buffered): array {
    while (($end = strpos($buffered, "\r\n\r\n")) === false) {
        $piece = @fread($c, 8192);

        if ($piece === false || $piece === '') {
            return ['closed', 0, 0];
        }

        $buffered .= $piece;
    }

    preg_match('~^HTTP/1\.1 (\d+)~', $buffered, $status);
    preg_match('~\r\ncontent-length: *(\d+)~i', substr($buffered, 0, $end), $length);
    $declared = (int) ($length[1] ?? 0);
    $got = strlen($buffered) - $end - 4;
    $buffered = '';

    while ($got < $declared) {
        $piece = @fread($c, min(16384, $declared - $got));

        if ($piece === false || $piece === '') {
            break;
        }

        $got += strlen($piece);
        $pace !== null && $pace($got / $declared);
    }

    return [$status[1] ?? '?', $declared, $got];
};

$warm = "GET /warm HTTP/1.1\r\nHost: t\r\n\r\n";
$reused = !str_starts_with($mode, 'fresh-');
$mode = $reused ? $mode : substr($mode, strlen('fresh-'));

if ($reused) {
    fwrite($c, $warm);
    $response();
}

$start = microtime(true);
$elapsed = fn(): float => microtime(true) - $start;
/* Sleeps until the share of the time that this share of the work may take. */
$pace = function (float $share) use ($elapsed, $seconds): void {
    $ahead = $share * $seconds - $elapsed();
    $ahead > 0 && usleep((int) ($ahead * 1e6));
};

$next = function () use ($c, $warm, $response): string {
    return @fwrite($c, $warm) ? $response()[0] : 'closed';
};

$closed_after = function () use ($c, $elapsed): string {
    $rest = @fread($c, 8192);

    return $rest === '' && !stream_get_meta_data($c)['timed_out']
        ? sprintf('closed after %.1f', $elapsed())
        : 'still open';
};

switch ($mode) {
    case 'upload':
        $steps = 20;
        $piece = str_repeat('u', 5000);
        fwrite($c, "POST $path HTTP/1.1\r\nHost: t\r\nContent-Length: " . $steps * strlen($piece) . "\r\n\r\n");

        for ($i = 1; $i <= $steps && @fwrite($c, $piece) !== false; $i++) {
            $pace($i / $steps);
        }

        echo 'status=', $response()[0], ' sent=', ($i - 1) * strlen($piece), ' next=', $next(), "\n";
        break;

    case 'get':
        fwrite($c, "GET $path HTTP/1.1\r\nHost: t\r\n\r\n");
        echo 'status=', $response()[0], ' next=', $next(), "\n";
        break;

    case 'read':
        fwrite($c, "GET $path HTTP/1.1\r\nHost: t\r\n\r\n");
        [$status, $declared, $got] = $response($pace);
        echo "status=$status ", $got === $declared ? 'whole' : "cut at $got of $declared", "\n";
        break;

    case 'read-two':
        fwrite($c, str_repeat("GET $path HTTP/1.1\r\nHost: t\r\n\r\n", 2));

        for ($i = 0; $i < 2; $i++) {
            $start = microtime(true);
            [$status, $declared, $got] = $response($pace);
            echo "status=$status ", $got === $declared ? 'whole' : "cut at $got of $declared", $i ? "\n" : ', ';
        }
        break;

    case 'deaf':
        fwrite($c, "GET $path HTTP/1.1\r\nHost: t\r\n\r\n");
        usleep((int) ($seconds * 1e6));
        break;

    case 'leave':
        fwrite($c, "GET $path HTTP/1.1\r\nHost: t\r\n\r\n");
        fread($c, 1000);
        usleep(200000);
        break;

    case 'idle':
        echo $closed_after(), "\n";
        break;

    case 'drip':
        fwrite($c, "GET / HTTP/1.1\r\nX-Drip: ");
        stream_set_timeout($c, 0, 200000);

        while ($elapsed() < 10 && !feof($c) && @fwrite($c, 'x') !== false) {
            @fread($c, 1);
        }

        echo $elapsed() < 10 ? sprintf('closed after %.1f', $elapsed()) : 'still open', "\n";
        break;

    case 'answered':
        [$path, $how] = explode('+', $path) + [1 => ''];
        $chunk = "10000\r\n" . str_repeat('a', 0x10000) . "\r\n";
        fwrite($c, "POST $path HTTP/1.1\r\nHost: t\r\nTransfer-Encoding: chunked\r\n\r\n" . $chunk);
        $statuses = [$response()[0]];

        if ($how === 'leave') {
            echo implode(' ', $statuses), "\n";
            break;
        }

        for ($i = 1; $i < ($how === 'long' ? 64 : 16); $i++) {
            @fwrite($c, $chunk);
            usleep(5000);
        }

        @fwrite($c, $how === 'broken' ? "zz\r\n" : "0\r\n\r\n" . $warm);
        $statuses[] = $response()[0];
        $statuses[1] !== 'closed' && $statuses[] = $next();
        echo implode(' ', $statuses), "\n";
        break;

    case 'stall':
        fwrite($c, "POST $path HTTP/1.1\r\nHost: t\r\nContent-Length: 1000\r\n\r\n" . str_repeat('s', 500));
        echo $closed_after(), "\n";
        break;
}
