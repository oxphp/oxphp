PHP_ARG_ENABLE([oxphp_test_internal_hook],
  [whether to enable the internal-call hook test extension],
  [AS_HELP_STRING([--enable-oxphp-test-internal-hook], [Enable oxphp_test_internal_hook])],
  [yes])

PHP_NEW_EXTENSION([oxphp_test_internal_hook], [oxphp_test_internal_hook.c], [$ext_shared])
