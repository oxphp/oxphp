<?php

// A worker entry whose bootstrap fails with a fatal error before its serve
// loop.

require '/nonexistent/bootstrap.php';
