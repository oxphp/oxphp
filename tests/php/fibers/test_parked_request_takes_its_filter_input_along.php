<?php

declare(strict_types=1);

// What filter_input() reads goes with its request too: PHP the worker runs while the
// request is parked is not answered from it, and the request finds it again, a neighbour
// having come and gone meanwhile. So does what mb_get_info() counts of the request's text.
//
// The line before this one left a task that holds an object whose destructor asks. It is
// released between two slices of this request, with no request started or ended in
// between: either would have emptied what filter_input() reads.

require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

$t = new TestCase('parked_request_takes_its_filter_input_along', 'fibers');

$file = sys_get_temp_dir() . '/oxphp-parked-input';
$own = static fn (): array => [
    filter_input(INPUT_GET, 'ox_parked'),
    filter_input(INPUT_COOKIE, 'ox_parked_cookie'),
    filter_input_array(INPUT_POST)['ox_parked_field'] ?? null,
];
$mine = ['outer', 'outer', 'outer'];

$illegal = mb_get_info('illegal_chars');
mb_convert_encoding("\xff", 'UTF-16', 'UTF-8');
$t->assertSame('mbstring counts an illegal character of this request', mb_get_info('illegal_chars'), $illegal + 1);

$t->assertFalse('nothing was released ahead of this request', is_file($file));
$t->assertSame('this request reads its own input', $own(), $mine);

for ($i = 0; $i < 250 && !is_file($file); $i++) {
    usleep(20_000);
    clearstatcache();
}
$seen = is_file($file) ? json_decode((string) file_get_contents($file), true) : null;
@unlink($file);
$t->assertSame(
    'code run while it was parked is told of no input',
    $seen['input'] ?? null,
    ['get' => null, 'cookie' => null, 'has' => false]
);
$t->assertSame('nor of its illegal character', $seen['illegal'] ?? null, 0);
$t->assertSame('this request reads its own still', $own(), $mine);
$t->assertSame('and has its illegal character', mb_get_info('illegal_chars'), $illegal + 1);

$t->assertSame(
    'nor does a neighbour that runs meanwhile read any but its own',
    fiber_inner_request('/tests/fibers/fixture_reads_its_filter_input.php?ox_inner=inner'),
    '{"ox_inner":"inner"}null'
);
$t->assertSame('and this request has its own after it', $own(), $mine);

$t->done();
