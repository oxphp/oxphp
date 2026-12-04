<?php
// The environment reaches $_SERVER under the names PHP's own registration
// gives it, and a variable of the request wins over one of the environment.
// The names come from tests/compose.default.yml.
require_once __DIR__ . '/../test_helper.php';
$t = new TestCase('env_vars_in_server', 'superglobals');
$t->assertKeyExists('LOG_LEVEL key exists in $_SERVER', $_SERVER, 'LOG_LEVEL');
$t->assertSame('value kept byte for byte', $_SERVER['OXPHP_TEST_ENV_VALUE'] ?? null, 'a b=c&d');
$t->assertSame('empty value kept', $_SERVER['OXPHP_TEST_ENV_EMPTY'] ?? null, '');
$t->assertSame('dot in the name becomes an underscore', $_SERVER['OXPHP_TEST_ENV_DOT'] ?? null, 'dot');
$t->assertFalse('no key with the dot', array_key_exists('OXPHP_TEST.ENV_DOT', $_SERVER));
$t->assertSame('bracket in the name opens an array', $_SERVER['OXPHP_TEST_ENV_NESTED'] ?? null, ['a' => 'nested']);
$t->assertTrue('numeric name is an integer key', array_key_exists(4711, $_SERVER) && in_array(4711, array_keys($_SERVER), true));
$t->assertSame('the request overrides the environment', $_SERVER['SCRIPT_NAME'], '/tests/superglobals/test_env_vars_in_server.php');

$value = &$_SERVER['OXPHP_TEST_ENV_VALUE'];
$value .= '!';
$t->assertSame('the value can be changed', $_SERVER['OXPHP_TEST_ENV_VALUE'], 'a b=c&d!');
$t->done();
