PHP_ARG_ENABLE([oxphp_test_eval],
  [whether to enable the code-evaluating test extension],
  [AS_HELP_STRING([--enable-oxphp-test-eval], [Enable oxphp_test_eval])],
  [yes])

PHP_NEW_EXTENSION([oxphp_test_eval], [oxphp_test_eval.c], [$ext_shared])
