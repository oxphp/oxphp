<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

// ini_restore() has PHP resolve the value of php.ini into a path of the request's own, and
// leaves the directive as one that was not changed. The path ends with that request, and the
// next is back under php.ini's.

$t = new TestCase('open_basedir_of_php_ini_outlives_a_request_that_restores_it', 'workerbasedir');

$t->assertSame('the bootstrap set none', OX_WORKER_BASEDIR_VALUE, 'php.ini');

$ask = static fn (string $path): mixed => worker_basedir_answer(worker_basedir_send($path));
$ini = ['value' => '/tmp:/var/www/html', 'public' => true, 'app' => true, 'other' => true];

$t->assertSame('a request is under the one of php.ini', $ask('fixture_reads_from_another_directory.php'), $ini);
$t->assertSame(
    'one sets the same and restores it',
    $ask('fixture_narrows.php?by=again&wait=0.1'),
    ['set' => true, 'before' => $ini, 'after' => $ini]
);
$t->assertSame('and the next is under the one of php.ini', $ask('fixture_reads_from_another_directory.php'), $ini);

$t->done();
