<?php
// Where PHP saw this request addressed, one line each, after one child span
// of its own.
oxphp_apm_end(oxphp_apm_start('origin.child'));

header('Content-Type: text/plain');
echo 'scheme=', $_SERVER['REQUEST_SCHEME'], "\n";
echo 'name=', $_SERVER['SERVER_NAME'], "\n";
echo 'port=', $_SERVER['SERVER_PORT'], "\n";
echo 'php=', PHP_VERSION, "\n";
