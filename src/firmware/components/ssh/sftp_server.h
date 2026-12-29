#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct sftp_session sftp_session_t;
typedef void (*sftp_send_fn)(void *user, const uint8_t *data, size_t len);

sftp_session_t *sftp_session_create(void);
void sftp_session_destroy(sftp_session_t *s);

/* Feed raw bytes from an SSH channel; complete SFTP v3 packets are processed and
 * responses are written via send(user, ...). Remaining partial packet bytes are kept. */
void sftp_session_input(sftp_session_t *s, const uint8_t *data, size_t len, sftp_send_fn send,
                        void *user);
