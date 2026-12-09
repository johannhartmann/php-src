PHP_ARG_ENABLE([suhosin-ng], [whether to build suhosin-ng],
  [AS_HELP_STRING([--enable-suhosin-ng], [Build the suhosin-ng Zend extension])],
  [no])

if test "$PHP_SUHOSIN_NG" != "no"; then
  AS_CASE([$host_os], [linux*], [], [AC_MSG_ERROR([suhosin-ng requires Linux])])

  ext_builddir=[]PHP_EXT_BUILDDIR()
  ext_dir=[]PHP_EXT_DIR()
  PHP_ADD_BUILD_DIR([$ext_builddir])
  PHP_ADD_BUILD_DIR([$ext_builddir/policy])
  PHP_ADD_BUILD_DIR([$ext_builddir/events])
  PHP_ADD_BUILD_DIR([$ext_builddir/adapters])
  PHP_ADD_BUILD_DIR([$ext_builddir/zend])
  dnl Keep the shell variable name distinct from the hyphenated library name.
  PHP_ADD_SOURCES_X([$ext_dir], [suhosin_ng.c policy/policy.c policy/operations.c policy/functions.c policy/http.c events/events.c adapters/operations.c adapters/code.c adapters/http.c zend/engine.c],
    [-DZEND_COMPILE_DL_EXT=1], [shared_objects_suhosin_ng], [yes])
  PHP_SHARED_MODULE([suhosin-ng], [shared_objects_suhosin_ng], [$ext_builddir], [], [yes])
  if test "$ext_builddir" = "."; then
    PHP_PECL_EXTENSION=suhosin-ng
    PHP_SUBST([PHP_PECL_EXTENSION])
  fi
fi
