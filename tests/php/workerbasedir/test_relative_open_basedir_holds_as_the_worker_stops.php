<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';

// The shutdown functions of a bootstrap run as its worker stops, under the restriction the
// bootstrap set, from whatever directory. The worker before this one left what it could read.

$t = new TestCase('relative_open_basedir_holds_as_the_worker_stops', 'workerbasedir');

$stopped = '/tmp/oxphp-worker-basedir/app/public/stopped';
$t->assertTrue('the worker before this one has stopped', is_file($stopped));
$t->assertSame(
    'and read what its bootstrap let it',
    json_decode((string) file_get_contents($stopped), true),
    ['app' => true, 'other' => false]
);

$t->done();
