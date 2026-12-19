<?php

// Run by spl_autoload() for fixture_script_variables_fatal.php?of=paused, with the
// globals for its variables.

$oxphpScriptPaused = OxphpScriptVariables::make();
OxphpScriptVariables::$waiting++;
OxphpScriptVariables::waitFor('scripts');
