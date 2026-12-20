<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// PHP marks an array or object while json_encode(), var_dump() or a comparison is in it,
// to tell one that holds itself. A fatal in the jsonSerialize(), __debugInfo() or
// __toString() called on the way left the marks, and a value the worker keeps then passed
// for recursive: json_encode() of it failed in every later request.

// Null when the inner request could not be sent.
$get = static function (string $path): ?string {
    $sock = stream_socket_client('tcp://127.0.0.1:80', $errno, $errstr, 3.0);
    if ($sock === false) {
        return null;
    }
    stream_set_timeout($sock, 10);
    fwrite($sock, "GET /tests/fibers/{$path} HTTP/1.0\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n");
    // Hooked: parks this request while the worker serves the inner one.
    $resp = (string) stream_get_contents($sock);
    fclose($sock);
    return $resp;
};
$walked = static fn (?string $resp): string => preg_match('/^WALKED:(.*)$/m', (string) $resp, $m) ? trim($m[1]) : 'none';

$t = new TestCase('fatal_while_a_kept_value_is_walked', 'fibers');

$forms = [
    'json' => '{"in":{"in":{"in":null,"hidden":[]},"hidden":[]},"hidden":[]}',
    'json_hidden' => '{"in":null,"hidden":[{"in":null,"hidden":[]}]}',
    'json_array' => '[[{"in":null,"hidden":[]}]]',
    'json_table' => '{"in":{"in":null,"hidden":[]},"more":1}',
    'json_guarded' => '{"in":{"hook":5}}',
    'json_hook' => '[{"in":{"hook":5}}]',
    'dump' => '["in"]=> NULL',
    'dump_guarded' => '["in"]=> NULL',
    'print' => '[in] =>',
    'export' => "'hook' => 5",
    'export_guarded' => "'hook' => 5",
    'walk' => '[1,[2,[3]]]',
    'yielded' => '[[{"in":null,"hidden":[]}]]',
    'equal' => 'bool(true)',
    'less' => 'bool(false)',
    'order' => 'int(0)',
    'switch' => 'matched',
    'in_array' => 'bool(true)',
    'in_array_temporary' => 'bool(true)',
    'in_array_loose' => 'bool(true)',
    'sort' => 'bool(true)',
    'handler' => 'bool(true)',
    'json_collection' => '[{"in":{"in":null,"hidden":[]},"hidden":[]}]',
    'on_json_array' => '{"0":[{"in":{"in":null,"hidden":[]},"hidden":[]}]}',
    'on_json_iterator' => '{"0":[{"in":{"in":null,"hidden":[]},"hidden":[]}]}',
    'on_json_fixed' => '[[{"in":{"in":null,"hidden":[]},"hidden":[]}]]',
    'on_export_array' => "'hook' => 5",
    'on_equal_array' => 'bool(true)',
    'on_equal_iterator' => 'bool(true)',
    'on_equal_storage' => 'bool(true)',
];
foreach (['static', 'property', 'global', 'function', 'method'] as $where) {
    $forms["in_{$where}"] = '[[{"in":null,"hidden":[]}]]';
}
foreach (['array', 'iterator', 'fixed', 'list', 'heap', 'storage', 'key', 'map', 'map_key', 'closure'] as $held) {
    $forms["on_dump_{$held}"] = '["in"]=> NULL';
}
if (PHP_VERSION_ID >= 80600) {
    $forms['clamp'] = 'bool(true)';
} else { // which takes no object from there on
    $forms['walk_object'] = '{"in":[1,[2,[3]]]}';
}
foreach ($forms as $form => $expected) {
    $before = $walked($get("fixture_fatal_while_walked.php?form={$form}"));
    $fatal = (string) $get("fixture_fatal_while_walked.php?form={$form}&fatal=1");
    $after = $walked($get("fixture_fatal_while_walked.php?form={$form}"));
    // So that the fatals do not add up to having the worker replaced.
    $get('fixture_fatal.php');
    $t->assertContains("{$form}: the value is gone over", $before, $expected);
    $t->assertContains("{$form}: a fatal ends it on the way", $fatal, 'OxphpWalkedFatal');
    $t->assertEqual("{$form}: and the next request has it gone over the same", $after, $before);
}

// The time limit is looked at once such a function has returned and what it was given is
// gone. That must not be taken for a value it was still going over.
foreach (['spent', 'spent_third'] as $form) {
    $spent = (string) $get("fixture_fatal_while_walked.php?form={$form}");
    $t->assertContains("{$form}: the time limit ends the call", $spent, 'Maximum execution time');
    $t->assertContains("{$form}: the worker serves the next request", (string) $get('fixture_fatal.php'), 'FRAMES:');
    $t->assertContains("{$form}: and goes over its values as before", $walked($get('fixture_fatal_while_walked.php?form=json')), $forms['json']);
}

$t->done();
