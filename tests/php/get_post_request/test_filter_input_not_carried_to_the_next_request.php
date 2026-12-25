<?php

declare(strict_types=1);

// ext/filter keeps the GET, POST and cookie input it has parsed in arrays of its
// own, one set per PHP thread, apart from $_GET, $_POST and $_COOKIE. A request
// that a thread serves after one that sent input must read none of that input
// through filter_has_var(), filter_input() or filter_input_array().
//
// Traditional mode has several threads, so two requests in a row are not sure
// to meet on one. This request, on a thread of its own, sends the one that
// carries input, then sends readers until one is served by the thread that
// served it. ?role= is either of those two inner requests.

$names = [INPUT_GET => 'oxfilter_token', INPUT_COOKIE => 'oxfilter_sid', INPUT_POST => 'oxfilter_pw'];

if (isset($_GET['role'])) {
    header('Content-Type: application/json');
    $seen = ['worker' => oxphp_worker_id()];
    foreach ($names as $type => $name) {
        $all = filter_input_array($type);
        $seen[$name] = [
            'has' => filter_has_var($type, $name),
            'one' => filter_input($type, $name),
            'all' => is_array($all) ? ($all[$name] ?? null) : null,
        ];
    }
    echo json_encode($seen);

    return;
}

require_once __DIR__ . '/../test_helper.php';

$send = static function (string $query, string $headers = '', string $body = ''): array {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 5.0);
    if ($sock === false) {
        throw new \RuntimeException("inner connect failed: $errstr ($errno)");
    }
    stream_set_timeout($sock, 10);
    $method = $body === '' ? 'GET' : 'POST';
    fwrite($sock, "$method /tests/get_post_request/" . basename(__FILE__) . "?$query HTTP/1.0\r\n"
        . "Host: 127.0.0.1\r\n$headers" . 'Content-Length: ' . strlen($body) . "\r\nConnection: close\r\n\r\n$body");
    $raw = (string) stream_get_contents($sock);
    fclose($sock);

    return json_decode(substr($raw, (int) strpos($raw, "\r\n\r\n") + 4), true) ?? ['raw' => $raw];
};

$sent = [INPUT_GET => 'seed-query-value', INPUT_COOKIE => 'seed-session-id', INPUT_POST => 'seed-body-secret'];
$seed = $send(
    'role=seed&oxfilter_token=' . $sent[INPUT_GET],
    'Cookie: oxfilter_sid=' . $sent[INPUT_COOKIE] . "\r\nContent-Type: application/x-www-form-urlencoded\r\n",
    'oxfilter_pw=' . $sent[INPUT_POST],
);

$read = null;
for ($tries = 1; $tries <= 200 && isset($seed['worker']); $tries++) {
    $read = $send('role=read');
    if (($read['worker'] ?? null) === $seed['worker']) {
        break;
    }
}

$t = new TestCase('filter_input_not_carried_to_the_next_request', 'get_post_request');
$t->meta('tries', $tries);

foreach ($names as $type => $name) {
    $t->assertSame("premise: the request that sent $name reads it", $seed[$name] ?? null, ['has' => true, 'one' => $sent[$type], 'all' => $sent[$type]]);
}
$t->assertTrue('premise: a later request was served by the same thread', isset($seed['worker']) && ($read['worker'] ?? null) === $seed['worker']);
foreach ($names as $name) {
    $t->assertSame("that request reads no $name", $read[$name] ?? null, ['has' => false, 'one' => null, 'all' => null]);
}

$t->done();
