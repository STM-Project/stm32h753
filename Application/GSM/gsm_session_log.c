#include "gsm_session_log.h"

#include <string.h>

#if defined(__arm__) || defined(__thumb__)
#include "FreeRTOS.h"
#include "task.h"
#define GSM_LOG_STORAGE __attribute__((section(".sdram")))
#else
#define GSM_LOG_STORAGE
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#endif

#define GSM_LOG_CAPACITY (64U * 1024U)

static char history[GSM_LOG_CAPACITY] GSM_LOG_STORAGE;
static size_t first, used;
static int wrapped;

void GSM_SessionLogCapture(const char *message)
{
	if (strncmp(message, "\r\n[GSM] ", 8) != 0)
		return;

	/* The web console carries diagnostics without personal SMS data. */
	static const char *const private_prefixes[] = {
		"SMS naglowek:", "SMS odebrany:", "SMS do ", "Nieznane polecenie SMS:",
		"RX: +CLIP:", "RX: +CDS:", "RX: +CUSD:", "RX: +CNUM:"
	};
	message += 2;
	for (size_t i = 0; i < sizeof private_prefixes / sizeof private_prefixes[0]; ++i)
		if (strncmp(message + 6, private_prefixes[i], strlen(private_prefixes[i])) == 0)
		{
			message = "[GSM] Zdarzenie SMS lub polaczenia (szczegoly na UART)";
			break;
		}

	size_t length = strlen(message);
	if (length >= GSM_LOG_CAPACITY - 1U)
		return;

	taskENTER_CRITICAL();
	while (used + length + 1U > GSM_LOG_CAPACITY)
	{
		char byte;
		do
		{
			byte = history[first];
			first = (first + 1U) % GSM_LOG_CAPACITY;
			--used;
		} while (used && byte != '\n');
		wrapped = 1;
	}
	size_t end = (first + used) % GSM_LOG_CAPACITY;
	size_t chunk = GSM_LOG_CAPACITY - end;
	if (chunk > length)
		chunk = length;
	memcpy(history + end, message, chunk);
	memcpy(history, message + chunk, length - chunk);
	history[(end + length) % GSM_LOG_CAPACITY] = '\n';
	used += length + 1U;
	taskEXIT_CRITICAL();
}

size_t GSM_SessionLogRead(char *out, size_t capacity)
{
	static const char empty[] = "Brak logow GSM.\n";
	static const char truncated[] = "Starsze wpisy usuniete z bufora.\n";
	if (!capacity)
		return 0;

	taskENTER_CRITICAL();
	size_t length = 0;
	if (!used || wrapped)
	{
		const char *notice = used ? truncated : empty;
		length = strlen(notice);
		if (length >= capacity)
			length = capacity - 1U;
		memcpy(out, notice, length);
	}
	size_t count = capacity - length - 1U;
	if (count > used)
		count = used;
	size_t chunk = GSM_LOG_CAPACITY - first;
	if (chunk > count)
		chunk = count;
	memcpy(out + length, history + first, chunk);
	memcpy(out + length + chunk, history, count - chunk);
	out[length + count] = '\0';
	taskEXIT_CRITICAL();
	return length + count;
}
