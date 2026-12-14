#ifndef DSH_LIBSSH2_SESSION_IO_H
#define DSH_LIBSSH2_SESSION_IO_H

#include <libssh2.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 在非阻塞会话上处理一个协议包。正数表示已处理，0 表示当前无完整包，
 * EAGAIN 表示须继续推进正在处理的协议操作，其余负值表示连接出错。 */
int dsh_libssh2_session_read_packet(LIBSSH2_SESSION *session);

#ifdef __cplusplus
}
#endif

#endif
