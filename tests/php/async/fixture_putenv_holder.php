<?php

declare(strict_types=1);

// Inner request of async/test_putenv_same_name_two_threads: sets the shared
// name, says so, and — unless ?hold=0 — holds it until the outer request has set
// it too. With ?probe=1 it does nothing: the outer request's sign that the only
// other worker has finished the request before it.

if (isset($_GET['probe'])) {
    echo 'probe';
    return;
}

$base = sys_get_temp_dir() . '/oxphp_putenv_shared_' . preg_replace('/[^0-9a-f]/', '', $_GET['id'] ?? '');

putenv('OX_PUTENV_SHARED=inner');
touch("{$base}.inner-set");
if (($_GET['hold'] ?? '1') === '0') {
    echo 'ended-at-once:' . getenv('OX_PUTENV_SHARED');
    return;
}

$deadline = microtime(true) + 5.0;
while (!is_file("{$base}.outer-set") && microtime(true) < $deadline) {
    usleep(10_000);
}
echo is_file("{$base}.outer-set") ? 'held-until-outer' : 'outer-never-set';
