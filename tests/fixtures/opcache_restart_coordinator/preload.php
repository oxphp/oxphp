<?php

declare(strict_types=1);

// Preloaded, so that a session session.auto_start decodes in a request's
// startup can hold one and wake it up there.
final class OpcacheRestartPoison
{
    public function __wakeup(): void
    {
        trigger_error('poisoned session', E_USER_ERROR);
    }
}
