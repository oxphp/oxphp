<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/lib.php';

// PHP resolves a relative open_basedir once, as a script sets it, and what it named then is
// what it goes on naming. So does one a worker's bootstrap set, for every request the worker
// serves, whatever directory that one changes to: first of all, after another that
// restricted itself further, and beside one that did and waits.

$value = $_GET['value'] ?? '';
$t = new TestCase('relative_open_basedir_stays_where_the_bootstrap_set_it_' . $value, 'workerbasedir');

$t->assertSame('the bootstrap set the value this block is about', OX_WORKER_BASEDIR_VALUE, $value);

$ask = static fn (string $path): mixed => worker_basedir_answer(worker_basedir_send($path));
$boots = ['value' => '..:/var/www/html', 'public' => true, 'app' => true, 'other' => false];

$t->assertSame(
    'a request that changes the directory stays in the bootstrap\'s',
    $ask('fixture_reads_from_another_directory.php'),
    $boots
);

foreach (['path' => WORKER_BASEDIR . '/app/public:/var/www/html', 'text' => $boots['value'], 'restore' => $boots['value']] as $by => $own) {
    $narrowed = ['value' => $own, 'public' => true, 'app' => false, 'other' => false];
    $expected = ['set' => true, 'before' => $narrowed, 'after' => $narrowed];

    $t->assertSame("$by: a request restricts itself further", $ask("fixture_narrows.php?by=$by"), $expected);
    $t->assertSame("$by: and the next one is back in the bootstrap's", $ask('fixture_reads_from_another_directory.php'), $boots);

    $waiting = worker_basedir_send("fixture_narrows.php?by=$by&wait=0.6");
    oxphp_sleep(0.2);
    $t->assertSame("$by: so is one beside it, while it waits", $ask('fixture_reads_from_another_directory.php'), $boots);
    $t->assertSame("$by: and it is as restricted past the wait as before", worker_basedir_answer($waiting), $expected);
}

$t->done();
