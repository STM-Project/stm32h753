#include "gsm_sim7022.h"
#include "gsm_a7672e.h"
#include <stdio.h>


__weak void GSM_SIM7022_OnLine(const char *line) { (void)line; }
__weak void GSM_SIM7022_OnSms(const char *header, const char *body) { (void)header; (void)body; }
__weak void GSM_SIM7022_OnResult(uint32_t tag, int result) { (void)tag; (void)result; }

/* SIM702x socket command family. Socket IDs are assigned by the modem. */
static int SIM7022_DataStart(SimcomLink *link)
{
	return Simcom_DataExchange(link, "AT+CGACT=1,1", NULL, 0, 60000U, NULL);
}

static int SIM7022_CloseSocket(SimcomLink *link)
{
	int socket = Simcom_Socket(link);
	if (socket < 0)
		return SIM7022_OK;
	char command[24];
	snprintf(command, sizeof command, "AT+CSOCL=%d", socket);
	int result = Simcom_DataExchange(link, command, NULL, 0, 15000U, NULL);
	if (result == SIM7022_OK)
		Simcom_SetSocket(link, -1);
	return result;
}

static int SIM7022_DataOpen(SimcomLink *link, const char *host, uint16_t port)
{
	int result = SIM7022_CloseSocket(link);
	if (result != SIM7022_OK)
		return result;
	result = Simcom_DataExchange(link, "AT+CSOC=1,1,1", NULL, 0, 5000U, "+CSOC:");
	if (result != SIM7022_OK)
		return result;
	char command[192];
	snprintf(command, sizeof command, "AT+CSOCON=%d,%u,\"%s\"",
	         Simcom_Socket(link), (unsigned)port, host);
	result = Simcom_DataExchange(link, command, NULL, 0, 60000U, NULL);
	if (result != SIM7022_OK)
		SIM7022_CloseSocket(link);
	return result;
}

static int SIM7022_DataSend(SimcomLink *link, const uint8_t *data, size_t length)
{
	int socket = Simcom_Socket(link);
	if (socket < 0)
		return SIM7022_ERROR;
	char command[32];
	snprintf(command, sizeof command, "AT+CSODSEND=%d,%u", socket, (unsigned)length);
	return Simcom_DataExchange(link, command, data, length, 60000U, "DATA ACCEPT:");
}

static int SIM7022_DataStop(SimcomLink *link)
{
	int result = SIM7022_CloseSocket(link);
	int deactivate = Simcom_DataExchange(link, "AT+CGACT=0,1", NULL, 0, 30000U, NULL);
	if (deactivate == SIM7022_OK)
		Simcom_SetSocket(link, -1);
	return result != SIM7022_OK ? result : deactivate;
}

static const SimcomProfile profile = {
	.name = "SIM7022",
	.voice_supported = 0,
	.data_start = SIM7022_DataStart,
	.data_open = SIM7022_DataOpen,
	.data_send = SIM7022_DataSend,
	.data_stop = SIM7022_DataStop,
	.on_line = GSM_SIM7022_OnLine,
	.on_sms = GSM_SIM7022_OnSms,
	.on_result = GSM_SIM7022_OnResult
};

BaseType_t GSM_SIM7022_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin)
{
	return Simcom_Start(&profile, uart, power_port, power_pin);
}

BaseType_t GSM_SIM7022_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_QueueCommand(command, timeout_ms, tag);
}

BaseType_t GSM_SIM7022_SetSmsNumber(const char *number)
{
	return Simcom_SetSmsNumber(number);
}

BaseType_t GSM_SIM7022_QueueSms(const char *number, const char *text, uint32_t tag)
{
	return Simcom_QueueSms(number, text, tag);
}

BaseType_t GSM_SIM7022_QueuePromptCommand(const char *command, const uint8_t *payload, size_t length, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_QueuePromptCommand(command, payload, length, timeout_ms, tag);
}

BaseType_t GSM_SIM7022_QueueDeleteSms(unsigned index, uint32_t tag)
{
	return Simcom_QueueDeleteSms(index, tag);
}

BaseType_t GSM_SIM7022_QueueSimPin(const char *pin, uint32_t tag)
{
	return Simcom_QueueSimPin(pin, tag);
}

BaseType_t GSM_SIM7022_QueueDial(const char *number, uint32_t tag)
{
	return Simcom_QueueDial(number, tag);
}

BaseType_t GSM_SIM7022_QueueHangup(uint32_t tag)
{
	return Simcom_QueueHangup(tag);
}

BaseType_t GSM_SIM7022_QueueGprsStart(const char *apn, const char *user, const char *password, uint32_t tag)
{
	return Simcom_QueueGprsStart(apn, user, password, tag);
}

BaseType_t GSM_SIM7022_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag)
{
	return Simcom_QueueGprsOpen(host, port, tag);
}

BaseType_t GSM_SIM7022_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag)
{
	return Simcom_QueueGprsSend(data, length, tag);
}

BaseType_t GSM_SIM7022_QueueGprsStop(uint32_t tag)
{
	return Simcom_QueueGprsStop(tag);
}
