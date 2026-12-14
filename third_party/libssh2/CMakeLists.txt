set(DSH_LIBSSH2_SRCS
  src/agent.c
  src/bcrypt_pbkdf.c
  src/channel.c
  src/comp.c
  src/chacha.c
  src/cipher-chachapoly.c
  src/crypt.c
  src/crypto.c
  src/dsh_session_io.c
  src/global.c
  src/hostkey.c
  src/keepalive.c
  src/kex.c
  src/knownhost.c
  src/mac.c
  src/misc.c
  src/packet.c
  src/pem.c
  src/poly1305.c
  src/publickey.c
  src/scp.c
  src/session.c
  src/sftp.c
  src/transport.c
  src/userauth.c
  src/userauth_kbd_packet.c
  src/version.c
)

add_library(dsh_libssh2 STATIC ${DSH_LIBSSH2_SRCS})
add_library(dsh::libssh2 ALIAS dsh_libssh2)

target_include_directories(dsh_libssh2
  SYSTEM PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
  PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_definitions(dsh_libssh2
  PRIVATE
    LIBSSH2_MBEDTLS=1
    LIBSSH2_HAVE_ZLIB=1
    _CRT_SECURE_NO_WARNINGS
)

if (NOT WIN32)
  target_compile_definitions(dsh_libssh2
    PRIVATE
      HAVE_ALLOCA_H=1
      HAVE_ARPA_INET_H=1
      HAVE_EXPLICIT_BZERO=1
      HAVE_GETTIMEOFDAY=1
      HAVE_INTTYPES_H=1
      HAVE_NETINET_IN_H=1
      HAVE_O_NONBLOCK=1
      HAVE_POLL=1
      HAVE_SELECT=1
      HAVE_SNPRINTF=1
      HAVE_STRTOLL=1
      HAVE_SYS_IOCTL_H=1
      HAVE_SYS_SELECT_H=1
      HAVE_SYS_SOCKET_H=1
      HAVE_SYS_TIME_H=1
      HAVE_SYS_UIO_H=1
      HAVE_SYS_UN_H=1
      HAVE_UNISTD_H=1
  )
endif()

target_link_libraries(dsh_libssh2
  PUBLIC
    dsh::mbedtls
    dsh::zlib
)

if (WIN32)
  target_link_libraries(dsh_libssh2 PUBLIC ws2_32 crypt32 user32)
endif()

if (MSVC)
  target_compile_options(dsh_libssh2 PRIVATE /W0 /O2)
else()
  target_compile_options(dsh_libssh2 PRIVATE -w -fPIC -O2)
endif()
