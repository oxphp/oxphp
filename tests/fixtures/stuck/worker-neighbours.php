<?php
// Worker-mode fixture for tests/stuck_classification.sh: one request parked in
// a cooperative sleep while short requests start and end beside it on the same
// worker thread.
oxphp_worker(function () {
    set_time_limit(0);
    if (($_GET['kind'] ?? '') === 'park') {
        oxphp_sleep(3600);
    }
    echo 'ok';
});
