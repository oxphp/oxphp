<?php
// Worker-mode entry: every request answers as probe.php does, on the worker's
// own request path.
oxphp_worker(function () {
    require __DIR__ . '/probe.php';
});
