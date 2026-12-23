dnl config.m4 for extension http_server

PHP_ARG_ENABLE([http-server],
  [whether to enable http_server support],
  [AS_HELP_STRING([--enable-http-server],
    [Enable http_server support])],
  [no])

PHP_ARG_ENABLE([http2],
  [whether to enable HTTP/2 support],
  [AS_HELP_STRING([--enable-http2],
    [Enable HTTP/2 support (auto-detected; requires nghttp2; use --disable-http2 to opt out)])],
  [yes],
  [no])

PHP_ARG_ENABLE([http3],
  [whether to enable HTTP/3 support],
  [AS_HELP_STRING([--enable-http3],
    [Enable HTTP/3 support (auto-detected; requires ngtcp2, nghttp3, OpenSSL >= 3.5; use --disable-http3 to opt out)])],
  [yes],
  [no])

PHP_ARG_ENABLE([websocket],
  [whether to enable WebSocket support],
  [AS_HELP_STRING([--enable-websocket],
    [Enable WebSocket (RFC 6455) support; uses bundled wslay (default: enabled)])],
  [yes],
  [no])

PHP_ARG_ENABLE([http-server-test-hooks],
  [whether to compile internal test hooks],
  [AS_HELP_STRING([--enable-http-server-test-hooks],
    [Compile internal C test hooks (e.g. reactor-pool self-test). For test/CI builds only; never enable for release.])],
  [no],
  [no])

PHP_ARG_ENABLE([tas-test-hooks],
  [whether to compile reliable-room test hooks],
  [AS_HELP_STRING([--enable-tas-test-hooks],
    [Compile the reliable-room fault-injection test hook (forces a full cross-worker mailbox so the retry path is reachable by tests). For test/CI builds only; never enable for release.])],
  [no],
  [no])

PHP_ARG_ENABLE([fault-injection],
  [whether to compile libfiu fault points],
  [AS_HELP_STRING([--enable-fault-injection],
    [Compile the libfiu fault points and the PHP functions that enable them (needs libfiu). For test/CI builds only; never enable for release.])],
  [no],
  [no])

PHP_ARG_WITH([openssl],
  [for OpenSSL TLS support],
  [AS_HELP_STRING([--with-openssl@<:@=DIR@:>@],
    [Enable TLS support via OpenSSL >= 3.0 (auto-detected; use --without-openssl to disable)])],
  [yes],
  [yes])

PHP_ARG_WITH([nghttp2],
  [for nghttp2 support],
  [AS_HELP_STRING([--with-nghttp2],
    [Path to nghttp2 library])],
  [no],
  [no])

PHP_ARG_WITH([ngtcp2],
  [for ngtcp2 support],
  [AS_HELP_STRING([--with-ngtcp2],
    [Path to ngtcp2 library])],
  [no],
  [no])

PHP_ARG_WITH([nghttp3],
  [for nghttp3 support],
  [AS_HELP_STRING([--with-nghttp3],
    [Path to nghttp3 library])],
  [no],
  [no])

PHP_ARG_ENABLE([http-compression],
  [whether to enable HTTP body compression],
  [AS_HELP_STRING([--enable-http-compression],
    [Enable HTTP body compression (auto-detected; prefers zlib-ng, falls back to zlib; use --disable-http-compression to opt out)])],
  [yes],
  [no])

PHP_ARG_ENABLE([brotli],
  [whether to enable Brotli compression],
  [AS_HELP_STRING([--enable-brotli],
    [Enable Brotli compression backend (auto-detected; requires libbrotlienc + libbrotlidec; use --disable-brotli to opt out). Implies --enable-http-compression.])],
  [yes],
  [no])

PHP_ARG_ENABLE([zstd],
  [whether to enable zstd compression],
  [AS_HELP_STRING([--enable-zstd],
    [Enable zstd compression backend (auto-detected; requires libzstd; use --disable-zstd to opt out). Implies --enable-http-compression.])],
  [yes],
  [no])

PHP_ARG_ENABLE([tests],
  [whether to build tests],
  [AS_HELP_STRING([--enable-tests],
    [Build unit tests (requires CMocka)])],
  [no],
  [no])

PHP_ARG_ENABLE([coverage],
  [whether to enable code coverage],
  [AS_HELP_STRING([--enable-coverage],
    [Enable code coverage (requires gcov)])],
  [no],
  [no])

if test "$PHP_HTTP_SERVER" != "no"; then
  dnl Hard ZTS requirement: worker/reactor pools run PHP threads
  dnl (Async\ThreadPool) and the core uses TSRM mutexes. Fail here with a
  dnl clear message instead of deep in compilation (tsrm_mutex_* undefined).
  AC_MSG_CHECKING([for ZTS (thread-safe) PHP])
  if test "$PHP_THREAD_SAFETY" = "yes"; then
    AC_MSG_RESULT([yes])
  else
    AC_MSG_ERROR([true_async_server requires a ZTS PHP build (--enable-zts); NTS is not supported])
  fi

  dnl Check for required headers
  AC_CHECK_HEADERS([sys/socket.h netinet/in.h arpa/inet.h execinfo.h])

  dnl Use bundled llhttp
  AC_MSG_CHECKING([for llhttp])
  AC_MSG_RESULT([using bundled llhttp])
  PHP_ADD_INCLUDE([$ext_srcdir/deps/llhttp/include])
  PHP_ADD_INCLUDE([$ext_builddir/deps/llhttp/include])
  AC_DEFINE([HAVE_LLHTTP], [1], [Whether llhttp is available])

  dnl Bundled wslay (RFC 6455 frame parser). Gated by --enable-websocket.
  dnl The wslay include path is added after PHP_NEW_EXTENSION (see the
  dnl include block near the bottom) — $ext_srcdir is not usable before it.
  if test "$PHP_WEBSOCKET" = "yes"; then
    AC_MSG_CHECKING([for wslay])
    AC_MSG_RESULT([using bundled wslay])
    AC_DEFINE([HAVE_WSLAY], [1], [Whether bundled wslay is available])
    AC_DEFINE([HAVE_HTTP_SERVER_WEBSOCKET], [1], [Whether WebSocket support is enabled])
  fi

  dnl Macro for checking library with pkg-config
  AC_DEFUN([PHP_CHECK_LIBRARY_PKG_CONFIG], [
    AC_PATH_PROG(PKG_CONFIG, pkg-config, no)

    if test -x "$PKG_CONFIG" && $PKG_CONFIG --exists $1; then
      $2_CFLAGS=`$PKG_CONFIG $1 --cflags`
      $2_LIBS=`$PKG_CONFIG $1 --libs`
      $2_VERSION=`$PKG_CONFIG $1 --modversion`

      AC_MSG_CHECKING([for $1])
      AC_MSG_RESULT([yes (version $$2_VERSION)])

      $3  dnl Success action
    else
      AC_MSG_CHECKING([for $1])
      AC_MSG_RESULT([no])

      $4  dnl Failure action
    fi
  ])

  dnl OpenSSL / TLS support (auto-detected — uses the same OpenSSL that PHP
  dnl itself is built against, so symbol/ABI stays consistent).
  dnl
  dnl --with-openssl      → auto-detect via pkg-config (default).
  dnl --with-openssl=DIR  → look under DIR/lib/pkgconfig first.
  dnl --without-openssl   → disable TLS support entirely.
  if test "$PHP_OPENSSL" != "no"; then
    dnl If a prefix was given, prepend its pkgconfig directory.
    if test "$PHP_OPENSSL" != "yes"; then
      if test -d "$PHP_OPENSSL/lib/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_OPENSSL/lib/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      elif test -d "$PHP_OPENSSL/lib64/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_OPENSSL/lib64/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      fi
    fi

    dnl pkg-config with a version constraint — call directly because the
    dnl generic PHP_CHECK_LIBRARY_PKG_CONFIG macro fails to quote $1 and
    dnl shell treats ">=" as a redirection.
    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
    AC_MSG_CHECKING([for OpenSSL >= 3.0])
    _http_server_openssl_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --atleast-version=3.0 openssl 2>/dev/null; then
        OPENSSL_CFLAGS=`"$PKG_CONFIG" --cflags openssl`
        OPENSSL_LIBS=`"$PKG_CONFIG" --libs openssl`
        OPENSSL_VERSION=`"$PKG_CONFIG" --modversion openssl`
        _http_server_openssl_ok=yes
      fi
    fi

    if test "$_http_server_openssl_ok" = "yes"; then
      AC_MSG_RESULT([yes (version $OPENSSL_VERSION)])
      PHP_EVAL_LIBLINE($OPENSSL_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($OPENSSL_CFLAGS)
      AC_DEFINE([HAVE_OPENSSL], [1], [Whether OpenSSL TLS support is available])

      dnl Linux kTLS opportunistic optimization — detect at configure time,
      dnl engage at runtime per connection (see docs/PLAN_TLS.md §7).
      _http_server_saved_cflags="$CFLAGS"
      CFLAGS="$CFLAGS $OPENSSL_CFLAGS"
      AC_CHECK_DECL([BIO_get_ktls_send], [
        AC_DEFINE([HAVE_KTLS], [1], [Whether OpenSSL exposes kTLS BIO controls])
      ], [], [[#include <openssl/bio.h>]])
      CFLAGS="$_http_server_saved_cflags"
    else
      AC_MSG_RESULT([no])
      if test "$PHP_OPENSSL" != "yes"; then
        AC_MSG_ERROR([OpenSSL >= 3.0 not found at $PHP_OPENSSL. Install it or use --without-openssl.])
      else
        AC_MSG_WARN([OpenSSL >= 3.0 not found via pkg-config; TLS support disabled. Install libssl-dev (or openssl@3 on macOS) to enable.])
      fi
    fi
  fi

  dnl HTTP/2 support. Version floor is 1.57.0 — earlier nghttp2 lacks the
  dnl built-in rapid-reset mitigation (CVE-2023-44487). See docs/PLAN_HTTP2.md §2.2.
  if test "$PHP_HTTP2" = "yes"; then
    if test "$PHP_NGHTTP2" != "no" -a "$PHP_NGHTTP2" != "yes"; then
      if test -d "$PHP_NGHTTP2/lib/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGHTTP2/lib/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      elif test -d "$PHP_NGHTTP2/lib64/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGHTTP2/lib64/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      fi
    fi

    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
    AC_MSG_CHECKING([for libnghttp2 >= 1.57])
    _http_server_nghttp2_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --atleast-version=1.57 libnghttp2 2>/dev/null; then
        NGHTTP2_CFLAGS=`"$PKG_CONFIG" --cflags libnghttp2`
        NGHTTP2_LIBS=`"$PKG_CONFIG" --libs libnghttp2`
        NGHTTP2_VERSION=`"$PKG_CONFIG" --modversion libnghttp2`
        _http_server_nghttp2_ok=yes
      fi
    fi

    if test "$_http_server_nghttp2_ok" = "yes"; then
      AC_MSG_RESULT([yes (version $NGHTTP2_VERSION)])
      PHP_EVAL_LIBLINE($NGHTTP2_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($NGHTTP2_CFLAGS)
      AC_DEFINE([HAVE_HTTP2], [1], [Whether HTTP/2 support is enabled])
    else
      AC_MSG_RESULT([no])
      AC_MSG_ERROR([libnghttp2 >= 1.57 not found. Install libnghttp2-dev (>= 1.57) or use --with-nghttp2=/path to a newer build. Version floor required for rapid-reset (CVE-2023-44487) mitigation.])
    fi
  fi

  dnl HTTP/3 support. Version floors per docs/PLAN_HTTP3.md §2:
  dnl   ngtcp2 >= 1.6.0, nghttp3 >= 1.4.0, OpenSSL >= 3.5.0 (QUIC API).
  dnl   libngtcp2_crypto_ossl is the OpenSSL glue that binds SSL_CTX* to
  dnl   ngtcp2_conn — required, not a nice-to-have.
  dnl Default: auto-detect — H3 is enabled if all prerequisites are present.
  dnl Use --disable-http3 to opt out.
  dnl Fail-soft policy: if any prerequisite is missing, emit a warning and
  dnl leave HAVE_HTTP_SERVER_HTTP3 undefined. The build completes and the
  dnl .so loads; H3 simply is not compiled in.
  if test "$PHP_HTTP3" = "yes"; then
    _http_server_http3_ok=yes

    if test "$PHP_NGTCP2" != "no" -a "$PHP_NGTCP2" != "yes"; then
      if test -d "$PHP_NGTCP2/lib/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGTCP2/lib/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      elif test -d "$PHP_NGTCP2/lib64/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGTCP2/lib64/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      fi
    fi
    if test "$PHP_NGHTTP3" != "no" -a "$PHP_NGHTTP3" != "yes"; then
      if test -d "$PHP_NGHTTP3/lib/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGHTTP3/lib/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      elif test -d "$PHP_NGHTTP3/lib64/pkgconfig"; then
        PKG_CONFIG_PATH="$PHP_NGHTTP3/lib64/pkgconfig:$PKG_CONFIG_PATH"
        export PKG_CONFIG_PATH
      fi
    fi

    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])

    dnl OpenSSL >= 3.5.0 — QUIC crypto callbacks (SSL_set_quic_tls_cbs)
    dnl arrived there. Reuse the earlier detection's OPENSSL_VERSION when
    dnl present rather than re-probing.
    AC_MSG_CHECKING([for OpenSSL >= 3.5 (HTTP/3)])
    _http_server_openssl35_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --atleast-version=3.5 openssl 2>/dev/null; then
        _http_server_openssl35_ok=yes
      fi
    fi
    if test "$_http_server_openssl35_ok" = "yes"; then
      AC_MSG_RESULT([yes])
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([HTTP/3 disabled: OpenSSL >= 3.5 is required for the QUIC TLS API (ngtcp2_crypto_ossl).])
      _http_server_http3_ok=no
    fi

    AC_MSG_CHECKING([for libngtcp2 >= 1.6])
    _http_server_ngtcp2_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --atleast-version=1.6 libngtcp2 2>/dev/null; then
        NGTCP2_CFLAGS=`"$PKG_CONFIG" --cflags libngtcp2`
        NGTCP2_LIBS=`"$PKG_CONFIG" --libs libngtcp2`
        NGTCP2_VERSION=`"$PKG_CONFIG" --modversion libngtcp2`
        _http_server_ngtcp2_ok=yes
      fi
    fi
    if test "$_http_server_ngtcp2_ok" = "yes"; then
      AC_MSG_RESULT([yes (version $NGTCP2_VERSION)])
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([HTTP/3 disabled: libngtcp2 >= 1.6 not found. Install libngtcp2-dev or use --with-ngtcp2=/path.])
      _http_server_http3_ok=no
    fi

    AC_MSG_CHECKING([for libngtcp2_crypto_ossl])
    _http_server_ngtcp2_ossl_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --exists libngtcp2_crypto_ossl 2>/dev/null; then
        NGTCP2_OSSL_CFLAGS=`"$PKG_CONFIG" --cflags libngtcp2_crypto_ossl`
        NGTCP2_OSSL_LIBS=`"$PKG_CONFIG" --libs libngtcp2_crypto_ossl`
        _http_server_ngtcp2_ossl_ok=yes
      fi
    fi
    if test "$_http_server_ngtcp2_ossl_ok" = "yes"; then
      AC_MSG_RESULT([yes])
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([HTTP/3 disabled: libngtcp2_crypto_ossl not found. Build ngtcp2 with --with-openssl.])
      _http_server_http3_ok=no
    fi

    AC_MSG_CHECKING([for libnghttp3 >= 1.4])
    _http_server_nghttp3_ok=no
    if test -x "$PKG_CONFIG"; then
      if "$PKG_CONFIG" --atleast-version=1.4 libnghttp3 2>/dev/null; then
        NGHTTP3_CFLAGS=`"$PKG_CONFIG" --cflags libnghttp3`
        NGHTTP3_LIBS=`"$PKG_CONFIG" --libs libnghttp3`
        NGHTTP3_VERSION=`"$PKG_CONFIG" --modversion libnghttp3`
        _http_server_nghttp3_ok=yes
      fi
    fi
    if test "$_http_server_nghttp3_ok" = "yes"; then
      AC_MSG_RESULT([yes (version $NGHTTP3_VERSION)])
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([HTTP/3 disabled: libnghttp3 >= 1.4 not found. Install libnghttp3-dev or use --with-nghttp3=/path.])
      _http_server_http3_ok=no
    fi

    if test "$_http_server_http3_ok" = "yes"; then
      PHP_EVAL_LIBLINE($NGTCP2_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($NGTCP2_CFLAGS)
      PHP_EVAL_LIBLINE($NGTCP2_OSSL_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($NGTCP2_OSSL_CFLAGS)
      PHP_EVAL_LIBLINE($NGHTTP3_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($NGHTTP3_CFLAGS)
      AC_DEFINE([HAVE_NGTCP2], [1], [Whether ngtcp2 is available])
      AC_DEFINE([HAVE_NGHTTP3], [1], [Whether nghttp3 is available])
      AC_DEFINE([HAVE_HTTP_SERVER_HTTP3], [1], [Whether HTTP/3 support is enabled])
    else
      dnl Record the user asked for H3 but we could not satisfy it — downstream
      dnl Makefile sources are still gated on $PHP_HTTP3; flip it to "no" so
      dnl build directories are not emitted for an empty build.
      PHP_HTTP3=no
    fi
  fi

  dnl HTTP body compression (issue #8). Default: auto-detect — enabled
  dnl if zlib-ng or zlib is present. Prefers zlib-ng for ~2–4x throughput
  dnl over stock zlib at the same compression level; falls back to system
  dnl zlib so the build never blocks on a missing optional dependency.
  dnl Fail-soft policy: if neither is found, emit a warning and leave
  dnl HAVE_HTTP_COMPRESSION undefined (build completes, feature absent).
  if test "$PHP_HTTP_COMPRESSION" = "yes"; then
    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
    _http_server_compression_ok=no

    AC_MSG_CHECKING([for zlib-ng])
    if test -x "$PKG_CONFIG" && "$PKG_CONFIG" --exists zlib-ng 2>/dev/null; then
      ZLIB_NG_CFLAGS=`"$PKG_CONFIG" --cflags zlib-ng`
      ZLIB_NG_LIBS=`"$PKG_CONFIG" --libs zlib-ng`
      ZLIB_NG_VERSION=`"$PKG_CONFIG" --modversion zlib-ng`
      AC_MSG_RESULT([yes (version $ZLIB_NG_VERSION)])
      PHP_EVAL_LIBLINE($ZLIB_NG_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($ZLIB_NG_CFLAGS)
      AC_DEFINE([HAVE_ZLIB_NG], [1], [Whether zlib-ng is available])
      AC_DEFINE([HAVE_HTTP_COMPRESSION], [1], [Whether HTTP body compression is enabled])
      _http_server_compression_ok=yes
    else
      AC_MSG_RESULT([no])

      AC_MSG_CHECKING([for zlib (fallback)])
      if test -x "$PKG_CONFIG" && "$PKG_CONFIG" --exists zlib 2>/dev/null; then
        ZLIB_CFLAGS=`"$PKG_CONFIG" --cflags zlib`
        ZLIB_LIBS=`"$PKG_CONFIG" --libs zlib`
        ZLIB_VERSION=`"$PKG_CONFIG" --modversion zlib`
        AC_MSG_RESULT([yes (version $ZLIB_VERSION)])
        PHP_EVAL_LIBLINE($ZLIB_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
        PHP_EVAL_INCLINE($ZLIB_CFLAGS)
        AC_DEFINE([HAVE_HTTP_COMPRESSION], [1], [Whether HTTP body compression is enabled])
        _http_server_compression_ok=yes
      else
        dnl Last resort — many systems have libz.so without a .pc file.
        AC_CHECK_LIB([z], [deflate], [
          PHP_ADD_LIBRARY([z], [1], [TRUE_ASYNC_SERVER_SHARED_LIBADD])
          AC_DEFINE([HAVE_HTTP_COMPRESSION], [1], [Whether HTTP body compression is enabled])
          _http_server_compression_ok=yes
          AC_MSG_RESULT([yes (linked via -lz)])
        ], [
          AC_MSG_RESULT([no])
        ])
      fi
    fi

    if test "$_http_server_compression_ok" != "yes"; then
      AC_MSG_WARN([HTTP body compression disabled: neither zlib-ng nor zlib found. Install libzlib-ng-dev or zlib1g-dev to enable.])
      PHP_HTTP_COMPRESSION=no
    fi
  fi

  dnl Brotli backend (issue #9). Plugs into the http_encoder vtable shipped
  dnl in phase 1; needs encode + decode libs (libbrotlienc + libbrotlidec).
  dnl Auto-detected; --disable-brotli opts out. Brotli without the gzip
  dnl base path makes no sense (the vtable lives in the compression layer),
  dnl so we silently skip detection when --disable-http-compression was
  dnl chosen.
  _http_server_brotli_ok=no
  if test "$PHP_BROTLI" = "yes" -a "$PHP_HTTP_COMPRESSION" = "yes"; then
    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
    AC_MSG_CHECKING([for libbrotlienc + libbrotlidec])
    if test -x "$PKG_CONFIG" && \
       "$PKG_CONFIG" --exists libbrotlienc libbrotlidec 2>/dev/null; then
      BROTLI_CFLAGS=`"$PKG_CONFIG" --cflags libbrotlienc libbrotlidec`
      BROTLI_LIBS=`"$PKG_CONFIG" --libs libbrotlienc libbrotlidec`
      BROTLI_VERSION=`"$PKG_CONFIG" --modversion libbrotlienc`
      AC_MSG_RESULT([yes (version $BROTLI_VERSION)])
      PHP_EVAL_LIBLINE($BROTLI_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($BROTLI_CFLAGS)
      AC_DEFINE([HAVE_HTTP_BROTLI], [1], [Whether Brotli compression backend is available])
      _http_server_brotli_ok=yes
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([Brotli backend disabled: libbrotlienc + libbrotlidec not found via pkg-config. Install libbrotli-dev to enable.])
      PHP_BROTLI=no
    fi
  fi

  dnl zstd backend (issue #9). Same shape as Brotli — single library, drops
  dnl into the encoder vtable. Auto-detected; --disable-zstd opts out.
  _http_server_zstd_ok=no
  if test "$PHP_ZSTD" = "yes" -a "$PHP_HTTP_COMPRESSION" = "yes"; then
    AC_PATH_PROG([PKG_CONFIG], [pkg-config], [no])
    AC_MSG_CHECKING([for libzstd])
    if test -x "$PKG_CONFIG" && "$PKG_CONFIG" --exists libzstd 2>/dev/null; then
      ZSTD_CFLAGS=`"$PKG_CONFIG" --cflags libzstd`
      ZSTD_LIBS=`"$PKG_CONFIG" --libs libzstd`
      ZSTD_VERSION=`"$PKG_CONFIG" --modversion libzstd`
      AC_MSG_RESULT([yes (version $ZSTD_VERSION)])
      PHP_EVAL_LIBLINE($ZSTD_LIBS, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      PHP_EVAL_INCLINE($ZSTD_CFLAGS)
      AC_DEFINE([HAVE_HTTP_ZSTD], [1], [Whether zstd compression backend is available])
      _http_server_zstd_ok=yes
    else
      AC_MSG_RESULT([no])
      AC_MSG_WARN([zstd backend disabled: libzstd not found via pkg-config. Install libzstd-dev to enable.])
      PHP_ZSTD=no
    fi
  fi

  dnl Unit tests support (CMocka)
  if test "$PHP_TESTS" = "yes"; then
    AC_CHECK_LIB(cmocka, _cmocka_run_group_tests, [
      PHP_ADD_LIBRARY(cmocka, 1, TRUE_ASYNC_SERVER_SHARED_LIBADD)
      AC_DEFINE(HAVE_CMOCKA, 1, [Whether CMocka is available])
    ], [
      AC_MSG_ERROR([CMocka library not found. Install libcmocka-dev])
    ])
  fi

  dnl Code coverage support. Counter updates are atomic: the reactors and the
  dnl worker pool run the same code on several threads, and a lost update
  dnl leaves a negative count that lcov 2 refuses to capture. CXXFLAGS carries
  dnl the flags to src/core/thread_queue.cc, the one C++ unit.
  if test "$PHP_COVERAGE" = "yes"; then
    CFLAGS="$CFLAGS -fprofile-arcs -ftest-coverage -fprofile-update=atomic"
    CXXFLAGS="$CXXFLAGS -fprofile-arcs -ftest-coverage -fprofile-update=atomic"
    LDFLAGS="$LDFLAGS -lgcov"
    AC_DEFINE(HAVE_COVERAGE, 1, [Whether code coverage is enabled])
  fi

  dnl Inter-thread message queue (issue #81) wraps the moodycamel C++ headers
  dnl (deps/concurrentqueue), so the extension needs a C++ toolchain and links
  dnl libstdc++. The single C++ TU is src/core/thread_queue.cc.
  PHP_REQUIRE_CXX()

  dnl Pin a modern C++ standard. The PHP/autoconf build does not set one, so
  dnl the compiler's default is used — fine for recent g++ (>= C++14) but
  dnl AppleClang and older toolchains can default to C++98, which moodycamel
  dnl rejects. CXXFLAGS only reaches the C++ TU (the C sources use CFLAGS), so
  dnl this never touches the C build. Probed newest-first so an unusual
  dnl compiler degrades to whatever it supports instead of failing outright.
  _http_server_saved_cxxflags="$CXXFLAGS"
  _http_server_cxxstd=""
  AC_LANG_PUSH([C++])
  for _http_server_std in -std=gnu++17 -std=c++17 -std=gnu++14 -std=c++14 -std=gnu++11 -std=c++11; do
    CXXFLAGS="$_http_server_saved_cxxflags $_http_server_std"
    AC_MSG_CHECKING([whether $CXX accepts $_http_server_std])
    AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])],
      [AC_MSG_RESULT([yes])
       _http_server_cxxstd="$_http_server_std"
       break],
      [AC_MSG_RESULT([no])])
  done
  AC_LANG_POP([C++])
  CXXFLAGS="$_http_server_saved_cxxflags $_http_server_cxxstd"

  dnl Define source files
  dnl Phase 1: HTTP/1.1 Parser
  dnl Phase 2: Server classes
  http_server_sources="
    src/room/room_hub.c
    src/room/room_tree.c
    src/room/php_room.c
    deps/llhttp/llhttp.c
    deps/llhttp/api.c
    deps/llhttp/http.c
    src/http_server.c
    src/http_server_config.c
    src/http_server_class.c
    src/core/http_connection.c
    src/core/conn_arena.c
    src/core/body_pool.c
    src/core/async_plain_event.c
    src/core/thread_queue.cc
    src/core/thread_mailbox.c
    src/core/reactor_pool.c
    src/core/reactor_pool_test_hooks.c
    src/core/fault_hooks.c
    src/core/response_wire.c
    src/core/response_delivery.c
    src/core/worker_dispatch.c
    src/core/server_scope.c
    src/core/worker_inbox.c
    src/core/worker_registry.c
    src/core/stats_registry.c
    src/core/rate_limit.c
    src/core/rate_limit_php.c
    src/http1/http_parser.c
    src/http1/http1_stream.c
    src/http1/http1_sendfile.c
    src/http1/http1_format.c
    src/formats/multipart_parser.c
    src/formats/multipart_processor.c
    src/formats/form_content_type.c
    src/http_request.c
    src/http_request_form.c
    src/http_form_vars.c
    src/http_response.c
    src/grpc/grpc.c
    src/grpc/grpc_call.c
    src/http_sse.c
    src/http_response_framing.c
    src/http_response_server_api.c
    src/http_body_stream.c
    src/http_mime.c
    src/http_date.c
    src/http_etag.c
    src/http_range.c
    src/http_rfc5987.c
    src/http_precompressed.c
    src/http_param_parse.c
    src/send_file.c
    src/http_send_file.c
    src/http_send_file_options.c
    src/uploaded_file.c
    src/core/http_protocol_handlers.c
    src/core/http_protocol_strategy.c
    src/core/http_known_strings.c
    src/log/http_log.c
    src/log/trace_context.c
    src/static/static_handler_class.c
    src/static/http_static_path.c
    src/static/http_static_cache.c
    src/static/http_static.c
    src/static/http_static_safety.c
  "

  dnl TLS-only TU split out of http_connection.c (BIO ring writer +
  dnl handshake/decrypt coroutine). Compiled only when OpenSSL is present
  dnl so non-TLS builds stay smaller.
  if test "$_http_server_openssl_ok" = "yes"; then
    http_server_sources="$http_server_sources src/core/tls_layer.c src/core/http_connection_tls.c"
  fi

  dnl HTTP/2 sources compile only when --enable-http2 succeeded and
  dnl HAVE_HTTP2 is defined. The build system is the single source of
  dnl truth — files are simply absent from the source list when disabled.
  if test "$PHP_HTTP2" = "yes"; then
    http_server_sources="$http_server_sources
      src/http2/http2_strategy.c
      src/http2/http2_session.c
      src/http2/http2_stream.c
      src/http2/http2_static_response.c
    "
  fi

  dnl Compression sources — gated by the same PHP_HTTP_COMPRESSION=yes
  dnl set by the detection block above. Layout under src/compression/
  dnl mirrors src/http2/ and src/http3/ — additional codecs (Brotli,
  dnl zstd) drop in here in phase 2 without touching the response path.
  if test "$PHP_HTTP_COMPRESSION" = "yes"; then
    http_server_sources="$http_server_sources
      src/compression/http_compression.c
      src/compression/http_compression_gzip.c
      src/compression/http_compression_defaults.c
      src/compression/http_compression_negotiate.c
      src/compression/http_compression_response.c
      src/compression/http_compression_request.c
      src/compression/http_compression_pool.c
    "
  fi

  if test "$_http_server_brotli_ok" = "yes"; then
    http_server_sources="$http_server_sources
      src/compression/http_compression_brotli.c
    "
  fi

  if test "$_http_server_zstd_ok" = "yes"; then
    http_server_sources="$http_server_sources
      src/compression/http_compression_zstd.c
    "
  fi

  dnl HTTP/3 sources — gated by the same PHP_HTTP3=yes set by the detection
  dnl block above. Files appear in the build only when H3 detection
  dnl succeeded; no internal #ifdef wrap is needed.
  if test "$PHP_HTTP3" = "yes"; then
    http_server_sources="$http_server_sources
      src/http3/http3_listener.c
      src/http3/http3_packet.c
      src/http3/http3_connection.c
      src/http3/http3_io.c
      src/http3/http3_callbacks.c
      src/http3/http3_dispatch.c
      src/http3/http3_steer.c
      src/http3/http3_static_response.c
      src/http3/http3_stream.c
      src/http3/http3_stream_pool.c
    "
  fi

  dnl WebSocket (RFC 6455) — bundled wslay frame parser + our strategy,
  dnl session bridge, handshake, dispatch and PHP object layer. Gated by
  dnl --enable-websocket (default yes). wss:// reuses the TLS send path;
  dnl RFC 8441 (H2) and permessage-deflate (RFC 7692) are follow-ups.
  if test "$PHP_WEBSOCKET" = "yes"; then
    http_server_sources="$http_server_sources
      deps/wslay/lib/wslay_event.c
      deps/wslay/lib/wslay_frame.c
      deps/wslay/lib/wslay_net.c
      deps/wslay/lib/wslay_queue.c
      deps/wslay/lib/wslay_stack.c
      src/websocket/websocket_strategy.c
      src/websocket/ws_session.c
      src/websocket/ws_handshake.c
      src/websocket/ws_dispatch.c
      src/websocket/php_websocket.c
    "

    dnl wslay_net.h pulls in <arpa/inet.h> / <netinet/in.h> (for htons/ntohs)
    dnl only when HAVE_ARPA_INET_H / HAVE_NETINET_IN_H are defined. Those land
    dnl in php_config.h, which the vendored wslay TUs never see — they include
    dnl only wslay headers, not php.h. Pass the defines explicitly (gated on the
    dnl AC_CHECK_HEADERS results above) so htons()/ntohs() are declared; strict
    dnl C99 compilers such as clang/zig-cc reject the implicit declaration.
    if test "$ac_cv_header_arpa_inet_h" = "yes"; then
      HTTP_SERVER_WSLAY_DEFS="$HTTP_SERVER_WSLAY_DEFS -DHAVE_ARPA_INET_H=1"
    fi
    if test "$ac_cv_header_netinet_in_h" = "yes"; then
      HTTP_SERVER_WSLAY_DEFS="$HTTP_SERVER_WSLAY_DEFS -DHAVE_NETINET_IN_H=1"
    fi
  fi

  dnl Hardening + diagnostic flags. Probed individually so old/non-GCC
  dnl toolchains don't break — flags that aren't accepted are dropped
  dnl silently. -fstack-protector-strong and -Wformat=2 are universally
  dnl supported on any Clang/GCC produced this decade; the rest are
  dnl belt-and-braces. _FORTIFY_SOURCE intentionally NOT added here
  dnl because (a) PHP debug builds compile -O0 and the macro warns,
  dnl (b) distros already pass it via system CFLAGS for release builds.
  HTTP_SERVER_HARDENING=""
  SAVE_CFLAGS="$CFLAGS"
  dnl -Wshadow excluded — Zend hash/zval helper macros legitimately
  dnl shadow names by design (`_z`, `__ht`, `_count`); enabling it
  dnl drowns the build log without surfacing any project bug.
  for flag in -fstack-protector-strong -Wformat=2 -Wstrict-prototypes -Wsign-compare; do
    AC_MSG_CHECKING([whether $CC accepts $flag])
    CFLAGS="$SAVE_CFLAGS $flag -Werror"
    AC_COMPILE_IFELSE([AC_LANG_PROGRAM([], [])],
      [AC_MSG_RESULT([yes])
       HTTP_SERVER_HARDENING="$HTTP_SERVER_HARDENING $flag"],
      [AC_MSG_RESULT([no])])
  done
  CFLAGS="$SAVE_CFLAGS"

  dnl Test-only C hooks (reactor-pool self-test, ...). Gated behind a define so
  dnl the hook is absent from a release build. Test/CI builds opt in.
  HTTP_SERVER_TEST_HOOKS_FLAG=""
  if test "$PHP_HTTP_SERVER_TEST_HOOKS" = "yes"; then
    AC_MSG_NOTICE([http_server: internal test hooks ENABLED — do not ship this build])
    HTTP_SERVER_TEST_HOOKS_FLAG="-DHTTP_SERVER_TEST_HOOKS=1"
  fi

  dnl Reliable-room fault-injection hook (forces a full cross-worker mailbox).
  dnl Same discipline as above: gated behind a define, absent from a release build.
  TAS_TEST_HOOKS_FLAG=""
  if test "$PHP_TAS_TEST_HOOKS" = "yes"; then
    AC_MSG_NOTICE([http_server: reliable-room test hooks ENABLED — do not ship this build])
    TAS_TEST_HOOKS_FLAG="-DTAS_TEST_HOOKS=1"
  fi

  dnl libfiu fault points (include/fiu-local.h). Without the flag they expand to
  dnl nothing and libfiu is neither needed nor linked.
  FAULT_INJECTION_FLAG=""
  if test "$PHP_FAULT_INJECTION" = "yes"; then
    AC_CHECK_LIB([fiu], [fiu_enable], [
      PHP_ADD_LIBRARY([fiu], [1], [TRUE_ASYNC_SERVER_SHARED_LIBADD])
    ], [
      AC_MSG_ERROR([--enable-fault-injection needs libfiu. Install libfiu-dev])
    ])
    AC_MSG_NOTICE([http_server: fault injection ENABLED — do not ship this build])
    FAULT_INJECTION_FLAG="-DFIU_ENABLE=1"
  fi

  dnl Create extension. The trailing "cxx" arg makes the shared module link
  dnl through $(CXX) so the C++ TU's runtime (libstdc++) is pulled in.
  PHP_NEW_EXTENSION(true_async_server, $http_server_sources, $ext_shared,, -Wall -Wextra -Wno-unused-parameter $HTTP_SERVER_HARDENING $HTTP_SERVER_TEST_HOOKS_FLAG $TAS_TEST_HOOKS_FLAG $FAULT_INJECTION_FLAG $HTTP_SERVER_WSLAY_DEFS, cxx)
  PHP_SUBST(TRUE_ASYNC_SERVER_SHARED_LIBADD)

  dnl Add include paths
  dnl $ext_srcdir (extension root) holds the flat public header
  dnl php_true_async_server.h — needed so include/php_http_server.h can
  dnl reach the module-entry declaration.
  PHP_ADD_INCLUDE([$ext_srcdir])
  PHP_ADD_INCLUDE([$ext_srcdir/include])
  PHP_ADD_INCLUDE([$ext_srcdir/src])
  PHP_ADD_INCLUDE([$ext_srcdir/src/core])
  PHP_ADD_INCLUDE([$ext_srcdir/deps/concurrentqueue])
  PHP_ADD_BUILD_DIR([$ext_builddir/src])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/core])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/http1])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/formats])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/log])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/static])
  PHP_ADD_BUILD_DIR([$ext_builddir/src/room])
  PHP_ADD_BUILD_DIR([$ext_builddir/deps/llhttp])

  if test "$PHP_HTTP2" = "yes"; then
    PHP_ADD_BUILD_DIR([$ext_builddir/src/http2])
  fi

  if test "$PHP_HTTP_COMPRESSION" = "yes"; then
    PHP_ADD_BUILD_DIR([$ext_builddir/src/compression])
  fi

  if test "$PHP_HTTP3" = "yes"; then
    PHP_ADD_BUILD_DIR([$ext_builddir/src/http3])
    PHP_ADD_INCLUDE([$ext_srcdir/src/http3])
  fi

  if test "$PHP_WEBSOCKET" = "yes"; then
    PHP_ADD_BUILD_DIR([$ext_builddir/deps/wslay/lib])
    PHP_ADD_BUILD_DIR([$ext_builddir/src/websocket])
    dnl wslay's own headers do #include <wslay/wslay.h>, so its include
    dnl directory is mandatory (llhttp is only included via relative path).
    PHP_ADD_INCLUDE([$ext_srcdir/deps/wslay/includes])
    PHP_ADD_INCLUDE([$ext_srcdir/include/websocket])
  fi
fi
