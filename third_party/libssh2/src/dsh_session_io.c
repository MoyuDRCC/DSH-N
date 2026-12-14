#include "transport.h"

#include "dsh_libssh2_session_io.h"

int dsh_libssh2_session_read_packet(LIBSSH2_SESSION *session)
{
    int rc = _libssh2_transport_read(session);

    /* 普通的缺数据允许主循环继续处理任务。若协议包处理或密钥交换
     * 已经启动，则先按 libssh2 的等待方向推进该操作，再发起其他请求。 */
    if(rc == LIBSSH2_ERROR_EAGAIN &&
       session->readPack_state == libssh2_NB_state_idle &&
       !(session->state & LIBSSH2_STATE_EXCHANGING_KEYS)) {
        return 0;
    }
    return rc;
}
