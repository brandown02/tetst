#ifndef DACP_CLIENT_H
#define DACP_CLIENT_H

#ifdef __cplusplus
extern "C" {
#endif

void dacp_init(void);
void dacp_set_credentials(const char *active_remote, const char *dacp_id);
void dacp_clear(void);
void dacp_send_command_async(const char *cmd);
void dacp_destroy(void);

#ifdef __cplusplus
}
#endif

#endif