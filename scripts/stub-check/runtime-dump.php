<?php
// Run under `oxphp run`: prints the symbol model of what the server registers.

require __DIR__ . '/reflect.php';

echo json_encode(['source' => 'runtime'] + stub_check_reflect(),
    JSON_PRETTY_PRINT | JSON_UNESCAPED_SLASHES | JSON_THROW_ON_ERROR), "\n";
