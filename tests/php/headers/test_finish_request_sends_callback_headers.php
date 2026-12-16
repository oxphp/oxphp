<?php

declare(strict_types=1);

// Runner-side test: oxphp_finish_request() on a response with no output sends
// its headers as PHP-FPM's fastcgi_finish_request() does, so a
// header_register_callback() callback still adds its header.

header_register_callback(static function (): void {
    header('X-Cb: ran');
});
header('Location: /elsewhere', true, 302);
oxphp_finish_request();
