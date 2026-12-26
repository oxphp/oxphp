<?php
// SIGABRT by number: the image has no pcntl, which defines the constant.
posix_kill(getmypid(), 6);
