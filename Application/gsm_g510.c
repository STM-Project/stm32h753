#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "task.h"
#include "_debug.h"
#include <stdio.h>
#include <string.h>

/* USART1 is initialized by CubeMX: PB14 TX, PB15 RX, 115200 8N1.
 * Call GSM_G510_Start(&huart1) after UART and scheduler startup.
 * PD11 drives the supply-enable circuit, active high by default.
 */
#define G510_POWER_ON_LEVEL GPIO_PIN_SET
#define G510_QUEUE_LENGTH 4
#define G510_COMMAND_MAX 192
#define G510_PAYLOAD_MAX 512
#define G510_LINE_MAX 544
#define G510_INIT_TIMEOUT 2000U
#define G510_REGISTRATION_PERIOD 5000U

enum { G510_OK = 0, G510_ERROR = -1, G510_TIMEOUT = -2, G510_IO_ERROR = -3 };

BaseType_t GSM_G510_Start(UART_HandleTypeDef *uart);
BaseType_t GSM_G510_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag);
BaseType_t GSM_G510_QueueSms(const char *number, const char *text, uint32_t tag);
BaseType_t GSM_G510_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag);

BaseType_t GSM_G510_QueueDeleteSms(unsigned index, uint32_t tag);
BaseType_t GSM_G510_QueueSimPin(const char *pin, uint32_t tag);
BaseType_t GSM_G510_QueueDial(const char *number, uint32_t tag);
BaseType_t GSM_G510_QueueHangup(uint32_t tag);
BaseType_t GSM_G510_QueueGprsStart(const char *apn, const char *user,
                                  const char *password, uint32_t tag);
BaseType_t GSM_G510_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag);
BaseType_t GSM_G510_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag);
BaseType_t GSM_G510_QueueGprsStop(uint32_t tag);

/* Callbacks execute in the GSM task. Copy strings before returning.
 * A +CMT header/body is delivered separately from AT command responses.
 * Authentication of SMS commands and alarm routing belong to the caller.
 */
void GSM_G510_OnLine(const char *line);
void GSM_G510_OnSms(const char *header, const char *body);
void GSM_G510_OnResult(uint32_t tag, int result);

__weak void GSM_G510_OnLine(const char *line) { (void)line; }
__weak void GSM_G510_OnSms(const char *header, const char *body) { (void)header; (void)body; }
__weak void GSM_G510_OnResult(uint32_t tag, int result) { (void)tag; (void)result; }

enum G510RequestKind { G510_COMMAND, G510_GPRS_ACTIVATE };

typedef struct
{
	enum G510RequestKind kind;
	char command[G510_COMMAND_MAX];
	uint8_t payload[G510_PAYLOAD_MAX];
	size_t length;
	uint32_t timeout_ms, tag;
} G510Request;

typedef struct
{
	char line[G510_LINE_MAX];
	char sms_header[G510_LINE_MAX];
	size_t length;
	uint32_t sms_started;
	int overflow, pending_sms, sim_ready, registered;
} G510Parser;

enum G510Event { G510_NO_EVENT, G510_LINE, G510_PROMPT, G510_UART_ERROR };

static TaskHandle_t gsmTask;
static QueueHandle_t gsmQueue;
static StaticQueue_t gsmQueueControl;
static uint8_t gsmQueueStorage[G510_QUEUE_LENGTH * sizeof(G510Request)]
	__attribute__((aligned(portBYTE_ALIGNMENT)));
static int gsmStarted;

static void G510_EnablePower(void)
{
	__HAL_RCC_GPIOD_CLK_ENABLE();
	GPIO_InitTypeDef gpio = {
		.Pin = GPIO_PIN_11,
		.Mode = GPIO_MODE_OUTPUT_PP,
		.Pull = GPIO_NOPULL,
		.Speed = GPIO_SPEED_FREQ_LOW
	};
	HAL_GPIO_WritePin(GPIOD, GPIO_PIN_11, G510_POWER_ON_LEVEL);
	HAL_GPIO_Init(GPIOD, &gpio);
}

/* Read short, bounded UART intervals. The parser is shared by idle polling
 * and active transactions, so unsolicited responses keep their boundaries.
 */
static enum G510Event G510_Read(UART_HandleTypeDef *uart, G510Parser *parser, int waiting_prompt)
{
	uint8_t byte;
	HAL_StatusTypeDef status = HAL_UART_Receive(uart, &byte, 1, 1);
	if (status == HAL_TIMEOUT)
	{
		vTaskDelay(1);
		return G510_NO_EVENT;
	}
	if (status != HAL_OK)
	{
		__HAL_UART_CLEAR_OREFLAG(uart);
		parser->length = 0;
		parser->overflow = 1;
		parser->pending_sms = 0;
		return G510_UART_ERROR;
	}
	if (waiting_prompt && !parser->pending_sms && !parser->overflow &&
	    !parser->length && byte == '>')
		return G510_PROMPT;
	if (byte == '\r')
		return G510_NO_EVENT;
	if (byte != '\n')
	{
		if (parser->length < sizeof parser->line - 1U)
			parser->line[parser->length++] = (char)byte;
		else
			parser->overflow = 1;
		return G510_NO_EVENT;
	}

	parser->line[parser->length] = '\0';
	int complete = !parser->overflow && (parser->length || parser->pending_sms);
	parser->length = 0;
	parser->overflow = 0;
	if (!complete)
	{
		parser->pending_sms = 0;
		return G510_NO_EVENT;
	}
	if (parser->pending_sms)
	{
		parser->pending_sms = 0;
		if ((uint32_t)(HAL_GetTick() - parser->sms_started) <= 2000U)
		{
			GSM_G510_OnSms(parser->sms_header, parser->line);
			return G510_NO_EVENT;
		}
	}
	char *line = parser->line;
	while (*line == ' ')
		++line;
	if (line != parser->line)
		memmove(parser->line, line, strlen(line) + 1U);
	if (!strncmp(parser->line, "+CMT:", 5))
	{
		strcpy(parser->sms_header, parser->line);
		parser->sms_started = HAL_GetTick();
		parser->pending_sms = 1;
		return G510_NO_EVENT;
	}
	if (!strncmp(parser->line, "+CPIN:", 6))
		parser->sim_ready = !strcmp(parser->line, "+CPIN: READY");
	if (!strncmp(parser->line, "+CREG:", 6))
	{
		unsigned mode, status;
		/* Read responses include <n>,<stat>; notifications can omit <n>. */
		if (sscanf(parser->line, "+CREG: %u , %u", &mode, &status) != 2 &&
		    sscanf(parser->line, "+CREG: %u", &status) != 1)
			status = 0;
		parser->registered = status == 1U || status == 5U;
	}
	return G510_LINE;
}

static int G510_Exchange(UART_HandleTypeDef *uart, G510Parser *parser, const char *command,
                         const uint8_t *payload, size_t length, uint32_t timeout_ms,
                         const char *expected_prefix)
{
	char wire[G510_COMMAND_MAX + 1];
	int count = snprintf(wire, sizeof wire, "%s\r", command);
	if (count < 1 || (size_t)count >= sizeof wire)
		return G510_ERROR;
	if (HAL_UART_Transmit(uart, (const uint8_t *)wire, (uint16_t)count, 200) != HAL_OK)
		return G510_IO_ERROR;

	int waiting_prompt = length != 0;
	int ack = 0, expected = expected_prefix == NULL;
	uint32_t start = HAL_GetTick();
	while ((uint32_t)(HAL_GetTick() - start) < timeout_ms)
	{
		enum G510Event event = G510_Read(uart, parser, waiting_prompt);
		if (event == G510_UART_ERROR)
			return G510_IO_ERROR;
		if (event == G510_PROMPT)
		{
			if (HAL_UART_Transmit(uart, payload, (uint16_t)length, 500) != HAL_OK)
				return G510_IO_ERROR;
			waiting_prompt = 0;
		}
		if (event != G510_LINE)
			continue;
		/* Do not forward echoes of SIM PIN and GPRS credentials. */
		if (!strcmp(parser->line, command))
			continue;
		GSM_G510_OnLine(parser->line);
		if (!strcmp(parser->line, "ERROR") || !strncmp(parser->line, "+CME ERROR:", 11) ||
		    !strncmp(parser->line, "+CMS ERROR:", 11) ||
		    !strcmp(parser->line, "NO CARRIER") || !strcmp(parser->line, "BUSY") ||
		    !strcmp(parser->line, "NO ANSWER"))
			return G510_ERROR;
		if (!strcmp(parser->line, "OK"))
		{
			if (waiting_prompt)
				return G510_ERROR;
			ack = 1;
		}
		if (expected_prefix && !strncmp(parser->line, expected_prefix, strlen(expected_prefix)))
			expected = 1;
		if (ack && expected)
			return G510_OK;
	}
	return G510_TIMEOUT;
}

static int G510_Init(UART_HandleTypeDef *uart, G510Parser *parser)
{
	/* Fibocom branch of Sandwitch modem_uart.c. Keep inbox entries and
	 * leave SIM PIN entry to an explicit command from the application.
	 */
	static const char *const required[] = {
		"AT", "ATE0", "AT+CPIN?", "AT+CREG?", "AT+CMGF=1",
		"AT+CNMI=2,2,0,1", "AT+CLIP=1"
	};
	parser->sim_ready = parser->registered = 0;
	for (unsigned i = 0; i < sizeof required / sizeof required[0]; ++i)
	{
		const char *command = required[i];
		int result = G510_Exchange(uart, parser, command, NULL, 0, G510_INIT_TIMEOUT, NULL);
		if (result != G510_OK)
			return result;
		if ((!strcmp(command, "AT+CPIN?") && !parser->sim_ready) ||
		    (!strcmp(command, "AT+CREG?") && !parser->registered))
			return G510_ERROR;
	}
	static const char *const optional[] = {
		"AT+COPS?", "AT+CNUM", "AT+CSMP=49,167", "AT+CSQ", "AT+CCLK?"
	};
	for (unsigned i = 0; i < sizeof optional / sizeof optional[0]; ++i)
		G510_Exchange(uart, parser, optional[i], NULL, 0, G510_INIT_TIMEOUT, NULL);
	return G510_OK;
}

static int G510_ProcessRequest(UART_HandleTypeDef *uart, G510Parser *parser,
                              const G510Request *request)
{
	if (request->kind == G510_GPRS_ACTIVATE)
	{
		int result = G510_Exchange(uart, parser, request->command, NULL, 0,
		                           request->timeout_ms, "+MIPCALL:");
		if (result != G510_OK)
			return result;
		result = G510_Exchange(uart, parser, "AT+GTSET=\"IPRFMT\",1", NULL, 0,
		                       G510_INIT_TIMEOUT, NULL);
		if (result != G510_OK)
			G510_Exchange(uart, parser, "AT+MIPCALL=0", NULL, 0, G510_INIT_TIMEOUT, NULL);
		return result;
	}
	return G510_Exchange(uart, parser, request->command, request->payload,
	                     request->length, request->timeout_ms, NULL);
}

static void G510_Task(void *argument)
{
	UART_HandleTypeDef *uart = argument;
	G510Parser parser = { 0 };
	G510Request request;
	uint32_t last_poll = HAL_GetTick() - G510_REGISTRATION_PERIOD;
	int initialized = 0;
	G510_EnablePower();
	vTaskDelay(pdMS_TO_TICKS(500));

	for (;;)
	{
		if (xQueueReceive(gsmQueue, &request, 0) == pdPASS)
		{
			int result = G510_ProcessRequest(uart, &parser, &request);
			if (result == G510_IO_ERROR || result == G510_TIMEOUT)
				initialized = 0;
			GSM_G510_OnResult(request.tag, result);
		}
		else if ((uint32_t)(HAL_GetTick() - last_poll) >= G510_REGISTRATION_PERIOD)
		{
			if (!initialized)
			{
				initialized = G510_Init(uart, &parser) == G510_OK;
				DbgDma(1, initialized ? "\r\nG510: configuration ready" : "\r\nG510: init pending");
			}
			else
			{
				int result = G510_Exchange(uart, &parser, "AT+CREG?", NULL, 0, G510_INIT_TIMEOUT, NULL);
				if (result == G510_OK)
					result = G510_Exchange(uart, &parser, "AT+CSQ", NULL, 0, G510_INIT_TIMEOUT, NULL);
				initialized = result == G510_OK && parser.registered;
			}
			last_poll = HAL_GetTick();
		}
		else
		{
			enum G510Event event = G510_Read(uart, &parser, 0);
			if (event == G510_LINE)
				GSM_G510_OnLine(parser.line);
			else if (event == G510_UART_ERROR)
				vTaskDelay(1);
		}
	}
}

BaseType_t GSM_G510_Start(UART_HandleTypeDef *uart)
{
	if (!uart || uart->Instance != USART1 ||
	    HAL_UART_GetState(uart) != HAL_UART_STATE_READY)
		return pdFAIL;
	if (gsmStarted)
		return pdPASS;
	if (!gsmQueue)
		gsmQueue = xQueueCreateStatic(G510_QUEUE_LENGTH, sizeof(G510Request),
		                             gsmQueueStorage, &gsmQueueControl);
	if (!gsmQueue)
		return pdFAIL;
	BaseType_t result = xTaskCreate(G510_Task, "GSM G510", 1536, uart,
	                               tskIDLE_PRIORITY + 1U, &gsmTask);
	gsmStarted = result == pdPASS;
	return result;
}

static BaseType_t G510_Queue(enum G510RequestKind kind, const char *command,
                            const uint8_t *payload, size_t length,
                            uint32_t timeout_ms, uint32_t tag)
{
	if (!gsmStarted || !command || strncmp(command, "AT", 2) ||
	    strlen(command) >= G510_COMMAND_MAX || strpbrk(command, "\r\n") ||
	    length > G510_PAYLOAD_MAX || (length && !payload) || !timeout_ms || timeout_ms > 120000U)
		return pdFAIL;
	G510Request request = { .kind = kind, .length = length, .timeout_ms = timeout_ms, .tag = tag };
	strcpy(request.command, command);
	if (length)
		memcpy(request.payload, payload, length);
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t GSM_G510_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag)
{
	return G510_Queue(G510_COMMAND, command, payload, length, timeout_ms, tag);
}

BaseType_t GSM_G510_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag)
{
	return GSM_G510_QueuePromptCommand(command, NULL, 0, timeout_ms, tag);
}

static int G510_IsPhoneNumber(const char *number)
{
	if (!number)
		return 0;
	const char *digits = number + (*number == '+');
	size_t count = strspn(digits, "0123456789");
	return count && count <= 15U && !digits[count];
}

BaseType_t GSM_G510_QueueSms(const char *number, const char *text, uint32_t tag)
{
	if (!G510_IsPhoneNumber(number) || !text || !text[0] || strpbrk(text, "\x1a\x1b"))
		return pdFAIL;
	size_t length = strlen(text);
	if (length > 160U)
		return pdFAIL;

	char command[32];
	uint8_t payload[161];
	snprintf(command, sizeof command, "AT+CMGS=\"%s\"", number);
	memcpy(payload, text, length);
	payload[length] = 0x1a;
	return GSM_G510_QueuePromptCommand(command, payload, length + 1U, 60000U, tag);
}


BaseType_t GSM_G510_QueueDeleteSms(unsigned index, uint32_t tag)
{
	if (!index || index > 65535U)
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "AT+CMGD=%u", index);
	return GSM_G510_QueueCommand(command, 5000U, tag);
}

BaseType_t GSM_G510_QueueSimPin(const char *pin, uint32_t tag)
{
	if (!pin)
		return pdFAIL;
	size_t length = strspn(pin, "0123456789");
	if (length < 4U || length > 8U || pin[length])
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "AT+CPIN=\"%s\"", pin);
	return GSM_G510_QueueCommand(command, 10000U, tag);
}

BaseType_t GSM_G510_QueueDial(const char *number, uint32_t tag)
{
	if (!G510_IsPhoneNumber(number))
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "ATD%s;", number);
	return GSM_G510_QueueCommand(command, 30000U, tag);
}

BaseType_t GSM_G510_QueueHangup(uint32_t tag)
{
	return GSM_G510_QueueCommand("ATH", 5000U, tag);
}

static int G510_IsQuotedArgument(const char *value)
{
	if (!value)
		return 0;
	for (; *value; ++value)
	{
		unsigned char ch = (unsigned char)*value;
		if (ch < 32U || ch > 126U || ch == '"' || ch == '\\')
			return 0;
	}
	return 1;
}

/* Sandwitch: MIPCALL -> GTSET IPRFMT -> MIPOPEN -> MIPSEND on socket 1.
 * Socket and peer status are reported as modem lines via GSM_G510_OnLine.
 * A success result for MIPOPEN means the modem accepted the AT command.
 */
BaseType_t GSM_G510_QueueGprsStart(const char *apn, const char *user,
                                  const char *password, uint32_t tag)
{
	if (!G510_IsQuotedArgument(apn) || !apn[0] ||
	    !G510_IsQuotedArgument(user) || !G510_IsQuotedArgument(password))
		return pdFAIL;
	char command[G510_COMMAND_MAX];
	int count = snprintf(command, sizeof command, "AT+MIPCALL=1,\"%s\",\"%s\",\"%s\"",
	                     apn, user, password);
	if (count < 0 || (size_t)count >= sizeof command)
		return pdFAIL;
	return G510_Queue(G510_GPRS_ACTIVATE, command, NULL, 0, 90000U, tag);
}

BaseType_t GSM_G510_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag)
{
	if (!G510_IsQuotedArgument(host) || !host[0] || !port)
		return pdFAIL;
	char command[G510_COMMAND_MAX];
	int count = snprintf(command, sizeof command, "AT+MIPOPEN=1,1201,\"%s\",%u,0",
	                     host, (unsigned)port);
	if (count < 0 || (size_t)count >= sizeof command)
		return pdFAIL;
	return GSM_G510_QueueCommand(command, 30000U, tag);
}

BaseType_t GSM_G510_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag)
{
	if (!data || !length || length >= G510_PAYLOAD_MAX ||
	    memchr(data, 0x1a, length) || memchr(data, 0x1b, length))
		return pdFAIL;
	uint8_t payload[G510_PAYLOAD_MAX];
	memcpy(payload, data, length);
	payload[length] = 0x1a;
	return GSM_G510_QueuePromptCommand("AT+MIPSEND=1", payload, length + 1U, 60000U, tag);
}

BaseType_t GSM_G510_QueueGprsStop(uint32_t tag)
{
	return GSM_G510_QueueCommand("AT+MIPCALL=0", 15000U, tag);
}
