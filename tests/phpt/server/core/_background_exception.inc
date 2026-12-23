<?php
/* Sends one request and returns "<path>: <status> <body>", or "<path>: no answer". */

function request(int $port, string $path): string
{
    $client = @stream_socket_client("tcp://127.0.0.1:$port", $errno, $error, 2);

    if ($client === false) {
        return "$path: no answer";
    }

    stream_set_timeout($client, 10);
    fwrite($client, "GET $path HTTP/1.1\r\nHost: x\r\nConnection: close\r\n\r\n");
    $answer = (string) stream_get_contents($client);
    fclose($client);

    if (!preg_match('~^HTTP/1\.1 (\d+) .*?\r\n\r\n(.*)$~s', $answer, $match)) {
        return "$path: no answer";
    }

    return "$path: $match[1] $match[2]";
}
