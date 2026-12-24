<?php
// Worker-mode fixture for tests/worker_scale_down.sh. The scenario is about the
// pool's scale-down path, not about the handler, so the handler does the least
// a handler can do — but it names the worker thread that answered rather than
// the process, because in worker mode every worker is a thread of the same
// process and a pid would identify nothing.
//
// `?ms=N` holds the worker thread for N milliseconds without a suspension
// point, so it takes no other request meanwhile and concurrent clients leave
// requests waiting in the queue.
oxphp_worker(function () {
    $ms = min(2000, max(0, (int) ($_GET['ms'] ?? 0)));
    if ($ms > 0) {
        usleep($ms * 1000);
    }
    header('Content-Type: text/plain');
    echo 'worker ', oxphp_worker_id(), "\n";
});
