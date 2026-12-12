#ifndef GSM_SESSION_LOG_H
#define GSM_SESSION_LOG_H

#include <stddef.h>

void GSM_SessionLogCapture(const char *message);
size_t GSM_SessionLogRead(char *out, size_t capacity);

#endif
