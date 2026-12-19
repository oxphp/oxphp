<?php

// Run by spl_autoload() for fixture_script_variables_fatal.php?of=beside, with the
// globals for its variables.

$oxphpScriptBeside = OxphpScriptVariables::make();
OxphpScriptVariables::$waiting++;
OxphpScriptVariables::waitFor('scripts');
