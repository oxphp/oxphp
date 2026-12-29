PHP_ARG_ENABLE([oxphp_test_slots],
  [whether to enable the slot-taking test extension],
  [AS_HELP_STRING([--enable-oxphp-test-slots], [Enable oxphp_test_slots])],
  [yes])

PHP_NEW_EXTENSION([oxphp_test_slots], [oxphp_test_slots.c], [$ext_shared])
