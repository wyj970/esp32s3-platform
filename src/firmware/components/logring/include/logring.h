#pragma once
#include <stddef.h>

/* Installs a vprintf hook that mirrors all ESP_LOG output into an 8KB ring buffer. */
void logring_init(void);

/* Copies buffered log text (oldest..newest) into out; returns bytes copied (NUL-terminated). */
int logring_read(char *out, size_t cap);

void logring_clear(void);
