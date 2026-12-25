<?php

declare(strict_types=1);

// Inner self-request for fibers/test_ini_a_request_changed_alone_goes_back_as_it_ends
// and fibers/test_ini_set_back_by_value_is_held_no_longer.
//
// Changes directives that stay on the worker while their request is paused, each
// to a value the worker does not start with, and ends without putting them back:
// those that go back as their request ends, and three session settings that wait
// for the worker to have nothing in flight.
//
// Must not suspend: it has to run and finish inside the window the outer request
// is parked for.

header('Content-Type: application/json');

$wanted = [
    'memory_limit'       => ini_get('memory_limit') === '-1' ? '512M' : '-1',
    'max_execution_time' => ini_get('max_execution_time') === '77' ? '78' : '77',
    'session.name'       => 'OXPHPINNERSID',
    'date.timezone'      => ini_get('date.timezone') === 'Pacific/Apia' ? 'Pacific/Fiji' : 'Pacific/Apia',
    'error_log'          => '/tmp/oxphp-inner-error.log',
];

ini_set('memory_limit', $wanted['memory_limit']);
set_time_limit((int) $wanted['max_execution_time']);
ini_set('session.name', $wanted['session.name']);
ini_set('date.timezone', $wanted['date.timezone']);
ini_set('error_log', $wanted['error_log']);

$waiting = [
    'session.save_path'         => ini_get('session.save_path') === '/tmp' ? '/var/tmp' : '/tmp',
    'session.serialize_handler' => ini_get('session.serialize_handler') === 'php_serialize' ? 'php' : 'php_serialize',
    // The default list and one more tag: one that does not start with the
    // default list raises a deprecation.
    'session.trans_sid_tags'    => 'a=href,area=href,frame=src,form=,img=src',
];
foreach ($waiting as $name => $value) {
    ini_set($name, $value);
}

$set = [];
foreach ($wanted + $waiting as $name => $_) {
    $set[$name] = ini_get($name);
}

echo json_encode(['wanted' => $wanted, 'waiting' => $waiting, 'set' => $set]);
