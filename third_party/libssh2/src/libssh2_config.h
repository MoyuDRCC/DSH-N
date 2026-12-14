#pragma once

#define HAVE_INTTYPES_H 1
#define HAVE_STRTOLL 1
#define HAVE_SNPRINTF 1

#if defined(_WIN32)
#  define HAVE_SELECT 1
#  define HAVE_IOCTLSOCKET 1
#else
#  define HAVE_UNISTD_H 1
#  define HAVE_SYS_SELECT_H 1
#  define HAVE_SYS_UIO_H 1
#  define HAVE_SYS_SOCKET_H 1
#  define HAVE_SYS_IOCTL_H 1
#  define HAVE_SYS_TIME_H 1
#  define HAVE_SYS_UN_H 1
#  define HAVE_ARPA_INET_H 1
#  define HAVE_NETINET_IN_H 1
#  define HAVE_GETTIMEOFDAY 1
#  define HAVE_POLL 1
#  define HAVE_SELECT 1
#  define HAVE_O_NONBLOCK 1
#endif
