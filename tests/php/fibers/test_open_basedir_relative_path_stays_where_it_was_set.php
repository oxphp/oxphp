<?php

declare(strict_types=1);

// require_once, not require: PHP_WORKERS=1 in this profile, so every test in it
// hits the same persistent worker and a bare require re-declares TestCase.
require_once __DIR__ . '/../test_helper.php';
require_once __DIR__ . '/fiber_park_registry.php';

// A relative open_basedir names the directory it named when the request set it,
// not the one it would name where the worker stands as the request comes back
// from a wait: PHP resolves it once, against the working directory of the time.

$t = new TestCase('open_basedir_relative_path_stays_where_it_was_set', 'fibers');

$reads = static fn (string $path): bool => @file_get_contents($path) !== false;
set_error_handler(null); // TestCase has one that throws, for @ too

$a = sys_get_temp_dir() . '/ox-basedir-a';
$b = sys_get_temp_dir() . '/ox-basedir-b';
foreach ([$a, $b] as $dir) {
    is_dir($dir) || mkdir($dir);
    file_put_contents($dir . '/f', 'x');
}

chdir($a);
$t->assertTrue('a relative restriction is taken', ini_set('open_basedir', '.:/var/www/html') !== false);
$seen = static fn (): array => [$reads($a . '/f'), $reads($b . '/f'), $reads('/etc/passwd')];
$t->assertSame('it covers the directory it was set in', $seen(), [true, false, false]);

oxphp_sleep(0.01);
$t->assertSame('and still does after a wait', $seen(), [true, false, false]);

$t->assertTrue('the web root is within it', chdir('/var/www/html'));
oxphp_sleep(0.01);
$t->assertSame('and after a wait elsewhere', $seen(), [true, false, false]);

$t->done();
