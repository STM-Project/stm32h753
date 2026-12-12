#ifndef NETWORK_SMTP_TEST_H
#define NETWORK_SMTP_TEST_H

#include <stddef.h>

/* Call from the HTTP settings owner task. The result is a static status string. */
const char *NetworkSmtpTestStart(void);
const char *NetworkSmtpTestStatus(void);
size_t NetworkSmtpTestReadLog(char *out, size_t capacity);

#endif
