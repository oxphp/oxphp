<?php

require_once __DIR__ . '/lib.php';

oxphp_worker(function () {
    echo run(basename(parse_url($_SERVER['REQUEST_URI'], PHP_URL_PATH), '.php'));
});
