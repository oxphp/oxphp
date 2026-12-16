<?php

declare(strict_types=1);

// Runner-side test: a script that sets more distinct header names than a
// response may carry is answered 500 rather than losing its connection.

for ($i = 0; $i < 30000; $i++) {
    header("X-H$i: v", false);
}
echo 'body';
