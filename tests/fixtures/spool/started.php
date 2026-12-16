<?php
// A stream started with oxphp_stream_start() that writes past the threshold
// before its first flush: what it wrote waits in a spool file until that
// flush, which sends it ahead of the rest of the stream.
header('Content-Type: application/octet-stream');
oxphp_stream_start();
readfile('/tmp/mid.bin');
sleep(2);
oxphp_stream_flush();
echo 'TAIL';
