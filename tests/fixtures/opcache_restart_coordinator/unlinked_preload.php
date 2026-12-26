<?php

declare(strict_types=1);

// Scenario J: compiled without the file that declares its parent, so PHP keeps
// the class but cannot link it, and each request that loads it does.
opcache_compile_file(__DIR__ . '/unlinked/child.php');
