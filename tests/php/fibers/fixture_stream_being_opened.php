<?php

declare(strict_types=1);

// Opens the stream of stream_open_probe.php, with ?as=open by fopen(), with
// ?as=include by including it, and with ?as=include_once by include_once of a path of
// its own, after telling the wrapper what to do with ?do=. An include opens its file in
// the middle of the compile, include_once ahead of it.
// Without ?do=, prints how the opens of a request that does nothing else end.
// See test_stream_being_opened_is_named_for_its_own_request.php.

require_once __DIR__ . '/stream_open_probe.php';

if (!isset($_GET['do'])) {
    echo 'OPENS: ', OxphpStreamOpenWrapper::opens(), "\n";
    return;
}

if ($_GET['do'] === 'fiber_before') {
    OxphpStreamOpenWrapper::$fiber = OxphpStreamOpenWrapper::suspended();
}
OxphpStreamOpenWrapper::$do = (string) $_GET['do'];
if (($_GET['as'] ?? '') === 'include') {
    include OxphpStreamOpenWrapper::PATH;
} elseif (($_GET['as'] ?? '') === 'include_once') {
    include_once OxphpStreamOpenWrapper::PATH . '/' . bin2hex(random_bytes(4));
} else {
    fopen(OxphpStreamOpenWrapper::PATH, 'r');
}
if (str_starts_with($_GET['do'], 'fiber_')) {
    OxphpStreamOpenWrapper::$fiber->resume();
    OxphpStreamOpenWrapper::$fiber = null;
}
echo "OPENED\n";
