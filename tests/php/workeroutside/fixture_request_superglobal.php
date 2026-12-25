<?php

// Inner self-request for
// workeroutside/test_request_superglobal_rebuilt_while_another_request_is_parked.
echo (string) ($_REQUEST['ox_req'] ?? 'none');
