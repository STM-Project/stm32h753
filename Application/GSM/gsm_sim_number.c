#include "gsm_sim_number.h"

#include <string.h>

#if defined(__arm__) || defined(__thumb__)
#include "FreeRTOS.h"
#include "task.h"
#else
/* The host rendering tests call this module on one thread. */
#define taskENTER_CRITICAL() ((void)0)
#define taskEXIT_CRITICAL() ((void)0)
#endif

static char sim_number[GSM_SIM_NUMBER_CAPACITY];

void GSM_SimNumberClear(void)
{
	taskENTER_CRITICAL();
	sim_number[0] = '\0';
	taskEXIT_CRITICAL();
}

void GSM_SimNumberCapture(const char *line)
{
	if (strncmp(line, "+CNUM:", 6) != 0)
		return;
	const char *field = line + 6 + strspn(line + 6, " \t");
	if (*field == '"')
	{
		field = strchr(field + 1, '"');
		if (!field)
			return;
		++field;
		field += strspn(field, " \t");
	}
	if (*field++ != ',')
		return;
	field += strspn(field, " \t");
	if (*field++ != '"')
		return;
	size_t sign = *field == '+';
	size_t digits = strspn(field + sign, "0123456789");
	size_t length = sign + digits;
	if (digits == 0 || digits > 15U || field[length] != '"')
		return;

	taskENTER_CRITICAL();
	if (sim_number[0] == '\0')
	{
		memcpy(sim_number, field, length);
		sim_number[length] = '\0';
	}
	taskEXIT_CRITICAL();
}

void GSM_SimNumberRead(char out[GSM_SIM_NUMBER_CAPACITY])
{
	taskENTER_CRITICAL();
	memcpy(out, sim_number, sizeof sim_number);
	taskEXIT_CRITICAL();
}
