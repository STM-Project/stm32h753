#include "gsm_a7672e.h"
#include "gsm_sim_number.h"
#include "queue.h"
#include "task.h"
#include "_debug.h"
#include "http_sensor_lcd.h"
#include "http_lcd_panels.h"
#include "wwwPages.h"
#include <stdio.h>
#include <string.h>

/* USART1 is initialized by CubeMX: PB14 TX, PB15 RX, 115200 8N1.
 * Pass the preconfigured GPIO output for the supply-enable circuit.
 * The supply enable is active high by default.
 */
#define Simcom_POWER_ON_LEVEL GPIO_PIN_SET
#define Simcom_QUEUE_LENGTH 4
#define Simcom_COMMAND_MAX 192
#define Simcom_PAYLOAD_MAX 512
#define Simcom_LINE_MAX 544
#define Simcom_RX_DMA_SIZE 8192U
#define Simcom_CACHE_LINE 32U
#define Simcom_INIT_TIMEOUT 2000U
#define Simcom_REGISTRATION_PERIOD 5000U

static const SimcomProfile *modem;

enum SimcomRequestKind {
	Simcom_COMMAND, Simcom_SMS_READ, Simcom_DATA_START, Simcom_DATA_OPEN,
	Simcom_DATA_SEND, Simcom_DATA_STOP
};

typedef struct
{
	enum SimcomRequestKind kind;
	char command[Simcom_COMMAND_MAX];
	uint8_t payload[Simcom_PAYLOAD_MAX];
	size_t length;
	uint32_t timeout_ms, tag;
	uint16_t port;
} SimcomRequest;

struct SimcomLink
{
	char line[Simcom_LINE_MAX];
	char sms_header[Simcom_LINE_MAX];
	size_t length;
	uint32_t sms_started;
	int overflow, pending_sms, sim_ready;
	int registered, searching, registration_denied, ceer_pending, sim_number_checked;
	int socket;
};

enum SimcomEvent { Simcom_NO_EVENT, Simcom_LINE, Simcom_PROMPT, Simcom_UART_ERROR };

static QueueHandle_t gsmQueue;
static StaticQueue_t gsmQueueControl;
static uint8_t gsmQueueStorage[Simcom_QUEUE_LENGTH * sizeof(SimcomRequest)]
	__attribute__((aligned(portBYTE_ALIGNMENT)));
static int gsmStarted;
static char gsmSmsNumber[17];

static struct
{
	UART_HandleTypeDef *uart;
	GPIO_TypeDef *power_port;
	uint16_t power_pin;
} gsmConfig;

/* DMA1 can access D2 SRAM. Separate cache lines prevent invalidating unrelated
 * data and keep the transmit buffer valid until the USART TC interrupt.
 */
static uint8_t gsmRxDma[Simcom_RX_DMA_SIZE]
	__attribute__((section(".d2_data"), aligned(Simcom_CACHE_LINE)));
static uint8_t gsmTxDma[Simcom_PAYLOAD_MAX]
	__attribute__((section(".d2_data"), aligned(Simcom_CACHE_LINE)));
static volatile uint32_t gsmRxWraps;
static uint32_t gsmRxConsumed;

static void Simcom_RxComplete(DMA_HandleTypeDef *dma)
{
	(void)dma;
	++gsmRxWraps;
}

static int Simcom_RxFailed(UART_HandleTypeDef *uart)
{
	return uart->RxState != HAL_UART_STATE_BUSY_RX ||
	       !READ_BIT(uart->Instance->CR3, USART_CR3_DMAR);
}

static HAL_StatusTypeDef Simcom_StartRxDma(UART_HandleTypeDef *uart)
{
	taskENTER_CRITICAL();
	gsmRxWraps = gsmRxConsumed = 0;
	SCB_InvalidateDCache_by_Addr((uint32_t *)gsmRxDma, sizeof gsmRxDma);
	HAL_StatusTypeDef status = HAL_UART_Receive_DMA(uart, gsmRxDma, sizeof gsmRxDma);
	/* TC counts full turns. Short replies are drained on the next task tick. */
	if (status == HAL_OK)
	{
		/* Keep the existing USART callbacks available to G510. In circular
		 * mode the HAL DMA completion callback only dispatches the RX event. */
		uart->hdmarx->XferCpltCallback = Simcom_RxComplete;
		__HAL_DMA_DISABLE_IT(uart->hdmarx, DMA_IT_HT);
	}
	taskEXIT_CRITICAL();
	return status;
}

static uint32_t Simcom_RxProduced(DMA_HandleTypeDef *dma)
{
	uint32_t pending, remaining, turns;
	uint32_t flag = __HAL_DMA_GET_TC_FLAG_INDEX(dma);
	taskENTER_CRITICAL();
	turns = gsmRxWraps;
	/* Account for a reload even if the DMA IRQ is pending. Re-read NDTR
	 * when a reload occurs while taking the snapshot.
	 */
	do
	{
		pending = __HAL_DMA_GET_FLAG(dma, flag);
		remaining = __HAL_DMA_GET_COUNTER(dma);
	} while (pending != __HAL_DMA_GET_FLAG(dma, flag));
	taskEXIT_CRITICAL();
	if (pending)
		return (turns + 1U) * Simcom_RX_DMA_SIZE +
		       (remaining ? Simcom_RX_DMA_SIZE - remaining : 0U);
	return turns * Simcom_RX_DMA_SIZE + Simcom_RX_DMA_SIZE - remaining;
}

static int Simcom_TransmitDma(UART_HandleTypeDef *uart, const uint8_t *bytes,
                            uint16_t length, uint32_t timeout_ms)
{
	if (uart->gState != HAL_UART_STATE_READY ||
	    HAL_DMA_GetState(uart->hdmatx) != HAL_DMA_STATE_READY)
		return 0;
	memcpy(gsmTxDma, bytes, length);
	size_t clean = (length + Simcom_CACHE_LINE - 1U) & ~(Simcom_CACHE_LINE - 1U);
	SCB_CleanDCache_by_Addr((uint32_t *)gsmTxDma, (int32_t)clean);
	if (HAL_UART_Transmit_DMA(uart, gsmTxDma, length) != HAL_OK)
		return 0;

	TickType_t started = xTaskGetTickCount();
	TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
	while (uart->gState != HAL_UART_STATE_READY && !Simcom_RxFailed(uart))
	{
		TickType_t elapsed = xTaskGetTickCount() - started;
		if (elapsed >= timeout)
			break;
		vTaskDelay(1);
	}
	if (uart->gState == HAL_UART_STATE_READY && !Simcom_RxFailed(uart) &&
	    HAL_DMA_GetError(uart->hdmatx) == HAL_DMA_ERROR_NONE)
		return 1;
	HAL_UART_AbortTransmit(uart);
	return 0;
}

BaseType_t Simcom_QueueSms(const char *number, const char *text, uint32_t tag);

static void Simcom_HandleSmsCommand(const char *header, const char *body);
static BaseType_t Simcom_Queue(enum SimcomRequestKind kind, const char *command,
                            const uint8_t *payload, size_t length,
                            uint32_t timeout_ms, uint32_t tag);

static void Simcom_QueueStoredSms(const char *line)
{
	char storage[3];
	unsigned index;
	char extra;
	if (sscanf(line, "+CMTI: \"%2[A-Z]\",%u %c", storage, &index, &extra) != 2)
	{
		DbgDma(1, "\r\n[GSM] SMS: niepoprawne powiadomienie +CMTI");
		return;
	}
	char command[24];
	snprintf(command, sizeof command, "AT+CMGR=%u", index);
	if (Simcom_Queue(Simcom_SMS_READ, command, (const uint8_t *)storage,
	               sizeof storage, Simcom_INIT_TIMEOUT, 0) != pdPASS)
		DbgDma(1, "\r\n[GSM] SMS: kolejka pelna, wiadomosc pozostala w pamieci");
}


static void Simcom_LogText(const char *label, const char *text, size_t length)
{
	/* Keep record boundaries even when incoming SMS contains control bytes. */
	do
	{
		char part[121];
		size_t count = length < sizeof part - 1U ? length : sizeof part - 1U;
		for (size_t i = 0; i < count; ++i)
		{
			unsigned char byte = (unsigned char)text[i];
			part[i] = byte < 32U || byte == 127U ? ' ' : (char)byte;
		}
		part[count] = 0;
		DbgVarDma(1, 180, "\r\n[GSM] %s: %s", label, part);
		text += count;
		length -= count;
	} while (length);
}

static void Simcom_LogLine(const char *line)
{
	/* Log modem state and protocol events. Arbitrary command echoes and
	 * TCP payloads may contain credentials, so log their length only.
	 */
	static const char *const prefixes[] = {
		"+CPIN:", "+CEREG:", "+COPS:", "+CSQ:", "+CCLK:",
		"+CMGS:", "+CMTI:", "+CNMI:", "+CPMS:", "+CDS:", "+CLIP:", "+CUSD:",
		"+CEER:", "+CME ERROR:", "+CMS ERROR:",
		"+NETOPEN:", "+NETCLOSE:", "+CIPOPEN:", "+CIPSEND:", "+IPCLOSE:",
		"+CIPRXGET:", "+CSOC:", "+CSOERR:", "+CSONMI:", "+CSORCV:", "+APP PDP:",
		"DATA ACCEPT:",
		"OK", "ERROR", "RING", "NO CARRIER", "BUSY", "NO ANSWER", "SIM READY"
	};
	for (unsigned i = 0; i < sizeof prefixes / sizeof prefixes[0]; ++i)
	{
		const char *prefix = prefixes[i];
		if ((prefix[strlen(prefix) - 1U] == ':' && !strncmp(line, prefix, strlen(prefix))) ||
		    !strcmp(line, prefix))
		{
			Simcom_LogText("RX", line, strlen(line));
			return;
		}
	}
	DbgVarDma(1, 96, "\r\n[GSM] RX: %u bajtow danych modemu", (unsigned)strlen(line));
}

static void Simcom_EnablePower(GPIO_TypeDef *port, uint16_t pin)
{
	HAL_GPIO_WritePin(port, pin, Simcom_POWER_ON_LEVEL);
}

/* Read short, bounded UART intervals. The parser is shared by idle polling
 * and active transactions, so unsolicited responses keep their boundaries.
 */
static enum SimcomEvent Simcom_Read(UART_HandleTypeDef *uart, SimcomLink *parser, int waiting_prompt)
{
	if (Simcom_RxFailed(uart))
		return Simcom_UART_ERROR;

	uint32_t produced = Simcom_RxProduced(uart->hdmarx);
	uint32_t available = produced - gsmRxConsumed;
	if (!available)
	{
		vTaskDelay(1);
		return Simcom_NO_EVENT;
	}
	uint8_t byte = 0;
	if (available <= Simcom_RX_DMA_SIZE)
	{
		size_t index = gsmRxConsumed & (Simcom_RX_DMA_SIZE - 1U);
		SCB_InvalidateDCache_by_Addr((uint32_t *)&gsmRxDma[index & ~(Simcom_CACHE_LINE - 1U)], Simcom_CACHE_LINE);
		byte = ((volatile uint8_t *)gsmRxDma)[index];
		produced = Simcom_RxProduced(uart->hdmarx);
		available = produced - gsmRxConsumed;
	}
	if (available > Simcom_RX_DMA_SIZE)
	{
		DbgVarDma(1, 128, "\r\n[GSM] RX DMA: bufor przepelniony (oczekuje %u B)", (unsigned)available);
		gsmRxConsumed = produced;
		parser->length = 0;
		parser->overflow = 1;
		parser->pending_sms = 0;
		return Simcom_UART_ERROR;
	}
	++gsmRxConsumed;
	if (waiting_prompt && !parser->pending_sms && !parser->overflow &&
	    !parser->length && byte == '>')
		return Simcom_PROMPT;
	if (byte == '\r')
		return Simcom_NO_EVENT;
	if (byte != '\n')
	{
		if (parser->length < sizeof parser->line - 1U)
			parser->line[parser->length++] = (char)byte;
		else
			parser->overflow = 1;
		return Simcom_NO_EVENT;
	}

	parser->line[parser->length] = '\0';
	int complete = !parser->overflow && (parser->length || parser->pending_sms);
	parser->length = 0;
	parser->overflow = 0;
	if (!complete)
	{
		parser->pending_sms = 0;
		return Simcom_NO_EVENT;
	}
	if (parser->pending_sms)
	{
		parser->pending_sms = 0;
		if ((uint32_t)(HAL_GetTick() - parser->sms_started) <= 2000U)
		{
			Simcom_LogText("SMS odebrany", parser->line, strlen(parser->line));
			Simcom_HandleSmsCommand(parser->sms_header, parser->line);
			modem->on_sms(parser->sms_header, parser->line);
			return Simcom_NO_EVENT;
		}
	}
	char *line = parser->line;
	while (*line == ' ')
		++line;
	if (line != parser->line)
		memmove(parser->line, line, strlen(line) + 1U);
	if (!strncmp(parser->line, "+CMTI:", 6))
		Simcom_QueueStoredSms(parser->line);

	const char *stored_sender = NULL;
	if (!strncmp(parser->line, "+CMGR: \"", 8))
	{
		const char *status_end = strchr(parser->line + 8, '"');
		if (status_end && status_end[1] == ',')
			stored_sender = status_end + 2;
	}
	if (stored_sender || !strncmp(parser->line, "+CMT:", 5))
	{
		if (stored_sender)
			snprintf(parser->sms_header, sizeof parser->sms_header, "+CMT:%s", stored_sender);
		else
			strcpy(parser->sms_header, parser->line);
		Simcom_LogText("SMS naglowek", parser->sms_header, strlen(parser->sms_header));
		parser->sms_started = HAL_GetTick();
		parser->pending_sms = 1;
		return Simcom_NO_EVENT;
	}
	GSM_SimNumberCapture(parser->line);
	if (!strncmp(parser->line, "+CPIN:", 6))
		parser->sim_ready = !strcmp(parser->line, "+CPIN: READY");
	if (!strncmp(parser->line, "+CEREG:", 7))
	{
		unsigned mode, status;
		/* Read responses include <n>,<stat>; notifications can omit <n>. */
		if (sscanf(parser->line, "+CEREG: %u , %u", &mode, &status) != 2 &&
		    sscanf(parser->line, "+CEREG: %u", &status) != 1)
			status = 0;
		if (status == 3U && !parser->registration_denied)
			parser->ceer_pending = 1;
		parser->registration_denied = status == 3U;
		parser->registered = status == 1U || status == 5U;
		parser->searching = status == 2U;
		const char *state = status == 1U ? "siec macierzysta" : status == 5U ? "roaming" :
		                    status == 2U ? "szukanie sieci" : status == 3U ? "odmowa rejestracji" :
		                    status == 0U ? "niezarejestrowany" : "nieznany stan";
		DbgVarDma(1, 120, "\r\n[GSM] Rejestracja (%u): %s", status, state);
	}
	return Simcom_LINE;
}

/* Returns zero for unrelated lines and a negative result for a matched
 * modem completion reporting failure. */
static int Simcom_ResultLine(const char *line, const char *expected, size_t length)
{
	if (!expected || strncmp(line, expected, strlen(expected)))
		return 0;
	unsigned socket, requested, sent;
	if (!strcmp(expected, "+CIPSEND:"))
		return sscanf(line, "+CIPSEND: %u , %u , %u", &socket, &requested, &sent) == 3 &&
		       socket == 0U && requested == length && sent == length ? 1 : -1;
	if (!strcmp(expected, "+CIPOPEN:"))
		return sscanf(line, "+CIPOPEN: %u , %u", &socket, &sent) == 2 &&
		       socket == 0U && sent == 0U ? 1 : -1;
	if (!strcmp(expected, "+NETOPEN:") || !strcmp(expected, "+NETCLOSE:"))
		return sscanf(line + strlen(expected), "%u", &sent) == 1 && sent == 0U ? 1 : -1;
	if (!strcmp(expected, "DATA ACCEPT:"))
		return sscanf(line, "DATA ACCEPT: %u", &sent) == 1 && sent == length ? 1 : -1;
	return 1;
}

static int Simcom_Exchange(UART_HandleTypeDef *uart, SimcomLink *parser, const char *command,
                         const uint8_t *payload, size_t length, uint32_t timeout_ms,
                         const char *expected_prefix)
{
	char wire[Simcom_COMMAND_MAX + 1];
	int count = snprintf(wire, sizeof wire, "%s\r", command);
	if (count < 1 || (size_t)count >= sizeof wire)
		return A7672E_ERROR;
	size_t name_length = strcspn(command, "=?; 0123456789");
	char name[32];
	if (name_length >= sizeof name)
		name_length = sizeof name - 1U;
	memcpy(name, command, name_length);
	name[name_length] = 0;
	DbgVarDma(1, 96, "\r\n[GSM] TX AT: %s%s", name, command[name_length] == '?' ? "?" : "");
	if (!Simcom_TransmitDma(uart, (const uint8_t *)wire, (uint16_t)count, 200))
	{
		DbgDma(1, "\r\n[GSM] USART1 TX: blad wysylania komendy");
		return A7672E_IO_ERROR;
	}

	int waiting_prompt = length != 0;
	int ack = 0, expected = expected_prefix == NULL;
	int data_accept = !strncmp(command, "AT+CSODSEND=", sizeof "AT+CSODSEND=" - 1U);
	uint32_t start = HAL_GetTick();
	while ((uint32_t)(HAL_GetTick() - start) < timeout_ms)
	{
		enum SimcomEvent event = Simcom_Read(uart, parser, waiting_prompt);
		if (event == Simcom_UART_ERROR)
			return A7672E_IO_ERROR;
		if (event == Simcom_PROMPT)
		{
			DbgVarDma(1, 96, "\r\n[GSM] %s: otrzymano >, wysylam %u B", name, (unsigned)length);
			if (!Simcom_TransmitDma(uart, payload, (uint16_t)length, 500))
			{
				DbgDma(1, "\r\n[GSM] USART1 TX: blad wysylania danych");
				return A7672E_IO_ERROR;
			}
			waiting_prompt = 0;
		}
		if (event != Simcom_LINE)
			continue;
		/* Do not forward echoes of SIM PIN and GPRS credentials. */
		if (!strcmp(parser->line, command))
			continue;
		Simcom_LogLine(parser->line);
		modem->on_line(parser->line);
		if (!strcmp(parser->line, "ERROR") || !strncmp(parser->line, "+CME ERROR:", 11) ||
		    !strncmp(parser->line, "+CMS ERROR:", 11) ||
		    !strcmp(parser->line, "NO CARRIER") || !strcmp(parser->line, "BUSY") ||
		    !strcmp(parser->line, "NO ANSWER"))
			return A7672E_ERROR;
		if (!strcmp(parser->line, "OK"))
		{
			if (waiting_prompt)
				return A7672E_ERROR;
			ack = 1;
		}
		int completion = Simcom_ResultLine(parser->line, expected_prefix, length);
		if (completion < 0)
			return A7672E_ERROR;
		if (completion > 0)
		{
			expected = 1;
			if (data_accept && !waiting_prompt)
				ack = 1;
		}
		if (!strcmp(command, "AT+CSOC=1,1,1") && !strncmp(parser->line, "+CSOC:", 6))
		{
			unsigned socket;
			if (sscanf(parser->line, "+CSOC: %u", &socket) != 1 || socket > 255U)
				return A7672E_ERROR;
			parser->socket = (int)socket;
		}
		if (ack && expected)
			return A7672E_OK;
	}
	DbgVarDma(1, 96, "\r\n[GSM] %s: timeout po %u ms", name, (unsigned)timeout_ms);
	return A7672E_TIMEOUT;
}

static int Simcom_PrepareSim(UART_HandleTypeDef *uart, SimcomLink *parser)
{
	/* Leave SIM PIN entry to an explicit command from the application. */
	static const char *const required[] = { "AT", "ATE0", "AT+CPIN?" };
	parser->sim_ready = 0;
	parser->sim_number_checked = 0;
	GSM_SimNumberClear();
	for (unsigned i = 0; i < sizeof required / sizeof required[0]; ++i)
	{
		const char *command = required[i];
		int result = Simcom_Exchange(uart, parser, command, NULL, 0, Simcom_INIT_TIMEOUT, NULL);
		if (result != A7672E_OK)
			return result;
	}
	if (!parser->sim_ready)
	{
		DbgDma(1, "\r\n[GSM] Czekam na gotowosc SIM. Sprawdz odpowiedz CPIN.");
		return A7672E_ERROR;
	}
	return A7672E_OK;
}

static void Simcom_ConfigureRegisteredModem(UART_HandleTypeDef *uart, SimcomLink *parser)
{
	int sms = Simcom_Exchange(uart, parser, "AT+CMGF=1", NULL, 0,
	                          Simcom_INIT_TIMEOUT, NULL);
	if (sms == A7672E_OK)
		sms = Simcom_Exchange(uart, parser, "AT+CNMI=2,2,0,1", NULL, 0,
		                      Simcom_INIT_TIMEOUT, NULL);
	DbgDma(1, sms == A7672E_OK ? "\r\n[GSM] Odbior SMS gotowy" :
	                            "\r\n[GSM] Konfiguracja SMS odrzucona lub bez odpowiedzi");
	if (modem->voice_supported)
		Simcom_Exchange(uart, parser, "AT+CLIP=1", NULL, 0, Simcom_INIT_TIMEOUT, NULL);
	static const char *const optional[] = { "AT+COPS?", "AT+CSQ", "AT+CCLK?" };
	for (unsigned i = 0; i < sizeof optional / sizeof optional[0]; ++i)
		Simcom_Exchange(uart, parser, optional[i], NULL, 0, Simcom_INIT_TIMEOUT, NULL);
}

int Simcom_DataExchange(SimcomLink *link, const char *command, const uint8_t *payload,
                        size_t length, uint32_t timeout_ms, const char *expected_prefix)
{
	return Simcom_Exchange(gsmConfig.uart, link, command, payload, length, timeout_ms,
	                       expected_prefix);
}

int Simcom_Socket(const SimcomLink *link)
{
	return link->socket;
}

void Simcom_SetSocket(SimcomLink *link, int socket)
{
	link->socket = socket;
}

static int Simcom_ProcessRequest(UART_HandleTypeDef *uart, SimcomLink *parser,
                              const SimcomRequest *request)
{
	if (request->kind == Simcom_SMS_READ)
	{
		char select_storage[20];
		snprintf(select_storage, sizeof select_storage, "AT+CPMS=\"%.2s\"",
		         (const char *)request->payload);
		int result = Simcom_Exchange(uart, parser, select_storage, NULL, 0,
		                           Simcom_INIT_TIMEOUT, NULL);
		if (result == A7672E_OK)
			result = Simcom_Exchange(uart, parser, request->command, NULL, 0,
			                       request->timeout_ms, NULL);
		return result;
	}
	switch (request->kind)
	{
	case Simcom_DATA_START:
	{
		int result = Simcom_DataExchange(parser, request->command, NULL, 0, 10000U, NULL);
		if (result == A7672E_OK)
			result = Simcom_DataExchange(parser, (const char *)request->payload,
			                            NULL, 0, 10000U, NULL);
		return result == A7672E_OK ? modem->data_start(parser) : result;
	}
	case Simcom_DATA_OPEN:
		return modem->data_open(parser, request->command, request->port);
	case Simcom_DATA_SEND:
		return modem->data_send(parser, request->payload, request->length);
	case Simcom_DATA_STOP:
		return modem->data_stop(parser);
	default:
		return Simcom_Exchange(uart, parser, request->command, request->payload,
		                       request->length, request->timeout_ms, NULL);
	}
}

static void Simcom_Task(void *argument)
{
	(void)argument;
	UART_HandleTypeDef *uart = gsmConfig.uart;
	SimcomLink parser = { .socket = -1 };
	SimcomRequest request;
	uint32_t last_poll = HAL_GetTick() - Simcom_REGISTRATION_PERIOD;
	int sim_ready = 0, configured = 0;
	DbgVarDma(1, 144, "\r\n[GSM] Start %s: USART1 %u b/s, PWR maska=0x%04X, stan=%u",
	          modem->name, (unsigned)uart->Init.BaudRate, (unsigned)gsmConfig.power_pin, (unsigned)Simcom_POWER_ON_LEVEL);
	while (Simcom_StartRxDma(uart) != HAL_OK)
	{
		DbgDma(1, "\r\n[GSM] Nie uruchomiono RX DMA, ponawiam");
		vTaskDelay(pdMS_TO_TICKS(500));
	}
	DbgDma(1, "\r\n[GSM] USART1: RX DMA Circular 8192 B, TX DMA Normal");
	Simcom_EnablePower(gsmConfig.power_port, gsmConfig.power_pin);
	DbgDma(1, "\r\n[GSM] PWR wlaczone, czekam 500 ms");
	vTaskDelay(pdMS_TO_TICKS(500));

	for (;;)
	{
		if (Simcom_RxFailed(uart))
		{
			DbgVarDma(1, 112, "\r\n[GSM] USART1 RX przerwany, HAL=0x%08X, wznawiam RX",
			          (unsigned)HAL_UART_GetError(uart));
			if (HAL_UART_AbortReceive(uart) != HAL_OK || Simcom_StartRxDma(uart) != HAL_OK)
			{
				vTaskDelay(pdMS_TO_TICKS(500));
				continue;
			}
			memset(&parser, 0, sizeof parser);
			parser.socket = -1;
			sim_ready = configured = 0;
		}
		if (parser.ceer_pending)
		{
			parser.ceer_pending = 0;
			DbgDma(1, "\r\n[GSM] Odmowa rejestracji, sprawdzam AT+CEER");
			int result = Simcom_Exchange(uart, &parser, "AT+CEER", NULL, 0,
			                           Simcom_INIT_TIMEOUT, "+CEER:");
			if (result != A7672E_OK)
				DbgVarDma(1, 120, "\r\n[GSM] CEER: brak raportu, wynik=%d", result);
			if (!Simcom_RxFailed(uart))
			{
				result = Simcom_Exchange(uart, &parser, "AT+CSQ", NULL, 0,
				                       Simcom_INIT_TIMEOUT, "+CSQ:");
				if (result != A7672E_OK)
					DbgVarDma(1, 120, "\r\n[GSM] CSQ po odmowie: brak pomiaru, wynik=%d", result);
			}
		}
		else if (xQueueReceive(gsmQueue, &request, 0) == pdPASS)
		{
			int result = Simcom_ProcessRequest(uart, &parser, &request);
			if (result == A7672E_IO_ERROR || result == A7672E_TIMEOUT)
				sim_ready = configured = 0;
			const char *kind = !strncmp(request.command, "AT+CMGS=", 8) ? "SMS wysylka" :
			                   request.kind >= Simcom_DATA_START ? "DANE" : "AT";
			DbgVarDma(1, 128, "\r\n[GSM] %s: %s, wynik=%d tag=%u",
			          kind, result == A7672E_OK ? "OK" : "BLAD", result, (unsigned)request.tag);
			modem->on_result(request.tag, result);
		}
		else if ((uint32_t)(HAL_GetTick() - last_poll) >= Simcom_REGISTRATION_PERIOD)
		{
			if (!sim_ready)
			{
				DbgDma(1, "\r\n[GSM] Inicjalizacja: AT i sprawdzenie SIM");
				sim_ready = Simcom_PrepareSim(uart, &parser) == A7672E_OK;
			}
			if (sim_ready &&
			    Simcom_Exchange(uart, &parser, "AT+CEREG?", NULL, 0, Simcom_INIT_TIMEOUT, "+CEREG:") == A7672E_OK &&
			    !parser.ceer_pending)
			{
				if (parser.searching)
					Simcom_Exchange(uart, &parser, "AT+CSQ", NULL, 0, Simcom_INIT_TIMEOUT, "+CSQ:");
				else if (parser.registered && !configured)
				{
					Simcom_ConfigureRegisteredModem(uart, &parser);
					configured = 1;
				}
				if (!parser.sim_number_checked && !parser.ceer_pending)
				{
					parser.sim_number_checked = 1;
					Simcom_Exchange(uart, &parser, "AT+CNUM", NULL, 0, Simcom_INIT_TIMEOUT, NULL);
				}
			}
			last_poll = HAL_GetTick();
		}
		else
		{
			enum SimcomEvent event = Simcom_Read(uart, &parser, 0);
			if (event == Simcom_LINE)
			{
				Simcom_LogLine(parser.line);
				modem->on_line(parser.line);
			}
			else if (event == Simcom_UART_ERROR)
				vTaskDelay(1);
		}
	}
}

BaseType_t Simcom_Start(const SimcomProfile *profile, UART_HandleTypeDef *uart,
                        GPIO_TypeDef *power_port, uint16_t power_pin)
{
	if (gsmStarted)
		return modem == profile && gsmConfig.uart == uart &&
		       gsmConfig.power_port == power_port && gsmConfig.power_pin == power_pin ? pdPASS : pdFAIL;
	if (!power_port || !power_pin || (power_pin & (power_pin - 1U)) ||
	    !uart || uart->Instance != USART1 ||
	    HAL_UART_GetState(uart) != HAL_UART_STATE_READY ||
	    !uart->hdmarx || uart->hdmarx->Init.Mode != DMA_CIRCULAR ||
	    !uart->hdmatx || uart->hdmatx->Init.Mode != DMA_NORMAL)
		return pdFAIL;

	if (!gsmQueue)
		gsmQueue = xQueueCreateStatic(Simcom_QUEUE_LENGTH, sizeof(SimcomRequest),
		                             gsmQueueStorage, &gsmQueueControl);
	if (!gsmQueue)
		return pdFAIL;
	modem = profile;
	gsmConfig.uart = uart;
	gsmConfig.power_port = power_port;
	gsmConfig.power_pin = power_pin;
	BaseType_t result = xTaskCreate(Simcom_Task, profile->name, 2048, NULL,
	                               tskIDLE_PRIORITY + 1U, NULL);
	gsmStarted = result == pdPASS;
	return result;
}

static BaseType_t Simcom_Queue(enum SimcomRequestKind kind, const char *command,
                            const uint8_t *payload, size_t length,
                            uint32_t timeout_ms, uint32_t tag)
{
	if (!gsmStarted || !command || strncmp(command, "AT", 2) ||
	    strlen(command) >= Simcom_COMMAND_MAX || strpbrk(command, "\r\n") ||
	    length > Simcom_PAYLOAD_MAX || (length && !payload) || !timeout_ms || timeout_ms > 120000U)
		return pdFAIL;
	SimcomRequest request = { .kind = kind, .length = length, .timeout_ms = timeout_ms, .tag = tag };
	strcpy(request.command, command);
	if (length)
		memcpy(request.payload, payload, length);
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t Simcom_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_Queue(Simcom_COMMAND, command, payload, length, timeout_ms, tag);
}

BaseType_t Simcom_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_QueuePromptCommand(command, NULL, 0, timeout_ms, tag);
}

static int Simcom_IsPhoneNumber(const char *number)
{
	if (!number)
		return 0;
	const char *digits = number + (*number == '+');
	size_t count = strspn(digits, "0123456789");
	return count && count <= 15U && !digits[count];
}

BaseType_t Simcom_QueueSms(const char *number, const char *text, uint32_t tag)
{
	if (!Simcom_IsPhoneNumber(number) || !text || !text[0] || strpbrk(text, "\x1a\x1b"))
		return pdFAIL;
	size_t length = strlen(text);
	if (length > 160U)
		return pdFAIL;

	char command[32];
	uint8_t payload[161];
	snprintf(command, sizeof command, "AT+CMGS=\"%s\"", number);
	memcpy(payload, text, length);
	payload[length] = 0x1a;
	BaseType_t result = Simcom_QueuePromptCommand(command, payload, length + 1U, 60000U, tag);
	DbgVarDma(1, 128, "\r\n[GSM] SMS do %s: %s, %u B, tag=%u", number,
	          result == pdPASS ? "w kolejce" : "odrzucony przez kolejke",
	          (unsigned)length, (unsigned)tag);
	return result;
}


BaseType_t Simcom_QueueDeleteSms(unsigned index, uint32_t tag)
{
	if (!index || index > 65535U)
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "AT+CMGD=%u", index);
	return Simcom_QueueCommand(command, 5000U, tag);
}

BaseType_t Simcom_QueueSimPin(const char *pin, uint32_t tag)
{
	if (!pin)
		return pdFAIL;
	size_t length = strspn(pin, "0123456789");
	if (length < 4U || length > 8U || pin[length])
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "AT+CPIN=\"%s\"", pin);
	return Simcom_QueueCommand(command, 10000U, tag);
}

BaseType_t Simcom_QueueDial(const char *number, uint32_t tag)
{
	if (!modem || !modem->voice_supported || !Simcom_IsPhoneNumber(number))
		return pdFAIL;
	char command[24];
	snprintf(command, sizeof command, "ATD%s;", number);
	return Simcom_QueueCommand(command, 30000U, tag);
}

BaseType_t Simcom_QueueHangup(uint32_t tag)
{
	return modem && modem->voice_supported ? Simcom_QueueCommand("ATH", 5000U, tag) : pdFAIL;
}

static int Simcom_IsQuotedArgument(const char *value)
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

BaseType_t Simcom_QueueGprsStart(const char *apn, const char *user,
                                        const char *password, uint32_t tag)
{
	if (!gsmStarted || !Simcom_IsQuotedArgument(apn) || !*apn ||
	    !Simcom_IsQuotedArgument(user) || !Simcom_IsQuotedArgument(password))
		return pdFAIL;
	SimcomRequest request = { .kind = Simcom_DATA_START, .tag = tag };
	int context = snprintf(request.command, sizeof request.command, "AT+CGDCONT=1,\"IP\",\"%s\"", apn);
	int auth = *user || *password ?
		snprintf((char *)request.payload, sizeof request.command,
		         "AT+CGAUTH=1,1,\"%s\",\"%s\"", user, password) :
		snprintf((char *)request.payload, sizeof request.command, "AT+CGAUTH=1,0");
	if (context < 0 || (size_t)context >= sizeof request.command ||
	    auth < 0 || (size_t)auth >= sizeof request.command)
		return pdFAIL;
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t Simcom_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag)
{
	if (!gsmStarted || !Simcom_IsQuotedArgument(host) || !*host || !port ||
	    strlen(host) >= Simcom_COMMAND_MAX - 40U)
		return pdFAIL;
	SimcomRequest request = { .kind = Simcom_DATA_OPEN, .tag = tag, .port = port };
	strcpy(request.command, host);
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t Simcom_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag)
{
	if (!gsmStarted || !data || !length || length > Simcom_PAYLOAD_MAX)
		return pdFAIL;
	SimcomRequest request = { .kind = Simcom_DATA_SEND, .tag = tag, .length = length };
	memcpy(request.payload, data, length);
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t Simcom_QueueGprsStop(uint32_t tag)
{
	if (!gsmStarted)
		return pdFAIL;
	SimcomRequest request = { .kind = Simcom_DATA_STOP, .tag = tag };
	return xQueueSend(gsmQueue, &request, 0);
}

BaseType_t Simcom_SetSmsNumber(const char *number)
{
	if (number && !Simcom_IsPhoneNumber(number))
		return pdFAIL;
	char authorized[sizeof gsmSmsNumber] = { 0 };
	if (number)
		strcpy(authorized, number);
	taskENTER_CRITICAL();
	memcpy(gsmSmsNumber, authorized, sizeof gsmSmsNumber);
	taskEXIT_CRITICAL();
	return pdPASS;
}

static int Simcom_SmsSender(const char *header, char sender[17])
{
	const char *start = header + sizeof "+CMT:" - 1U;
	while (*start == ' ')
		++start;
	if (*start++ != '"')
		return 0;
	const char *end = strchr(start, '"');
	if (!end || end - start >= 17)
		return 0;
	memcpy(sender, start, (size_t)(end - start));
	sender[end - start] = '\0';
	if (!Simcom_IsPhoneNumber(sender))
		return 0;
	taskENTER_CRITICAL();
	int authorized = !strcmp(sender, gsmSmsNumber);
	taskEXIT_CRITICAL();
	return authorized;
}

/* Read one complete port number before ignoring any suffix. */
static unsigned Simcom_SmsPort(const char *text, const char *prefix, unsigned limit)
{
	size_t length = strlen(prefix);
	if (strncmp(text, prefix, length))
		return 0;
	text += length;
	if (*text < '1' || *text > '9')
		return 0;
	unsigned port = (unsigned)(*text++ - '0');
	if (*text >= '0' && *text <= '9')
		port = port * 10U + (unsigned)(*text++ - '0');
	if (*text >= '0' && *text <= '9')
		return 0;
	return port <= limit ? port : 0;
}

static void Simcom_FormatTenths(char out[9], int16_t value)
{
	unsigned magnitude = (unsigned)(value < 0 ? -value : value);
	snprintf(out, 9, "%s%u.%u", value < 0 ? "-" : "", magnitude / 10U, magnitude % 10U);
}

static void Simcom_SmsThresholds(const char *sender, unsigned port, unsigned humidity)
{
	HttpSensorSettings values[2];
	if (!HTTP_SensorLCDRead(port, values))
	{
		Simcom_QueueSms(sender, "Ustawienia czujnika jeszcze niedostepne.", 0);
		return;
	}
	const HttpSensorSettings *v = &values[humidity];
	char max1[9], max2[9], min1[9], min2[9], hist[9], correction[9];
	Simcom_FormatTenths(max1, v->max1);
	Simcom_FormatTenths(max2, v->max2);
	Simcom_FormatTenths(min1, v->min1);
	Simcom_FormatTenths(min2, v->min2);
	Simcom_FormatTenths(hist, v->hysteresis);
	Simcom_FormatTenths(correction, v->correction);
	char reply[161];
	snprintf(reply, sizeof reply,
	         "111 %s%hu:\r\nNazwa: %.30s\r\nPmax1: %.7s\r\nPmax2: %.7s\r\nPmin1: %.7s\r\nPmin2: %.7s\r\nHist: %.7s\r\nKorekt: %.7s\r\nZwlok: %02u:%02u",
	         humidity ? "Rh" : "T", (unsigned short)port, v->name, max1, max2, min1, min2, hist, correction,
	         (unsigned)v->delay_seconds / 60U, (unsigned)v->delay_seconds % 60U);
	Simcom_QueueSms(sender, reply, 0);
}

static int Simcom_IsTemperatureMode(unsigned mode)
{
	return mode == HTTP_MODE_TEMP || mode == HTTP_MODE_TEMP_RHU || mode == HTTP_MODE_PT1000;
}

/* Read the same immutable status snapshot as the H7 display. Send at most
 * three compact SMS messages instead of truncating the 33-port report.
 */
static void Simcom_SmsReport(const char *sender, int temperatures_only)
{
	HTTP_LCDPanelData *data = pvPortMalloc(sizeof *data);
	if (!data)
	{
		DbgDma(1, "\r\n[GSM] Raport SMS: brak pamieci na odczyty H7");
		Simcom_QueueSms(sender, "Brak pamieci na raport H7.", 0);
		return;
	}
	if (!HTTP_LCDPanelReadFresh(data))
	{
		vPortFree(data);
		DbgDma(1, "\r\n[GSM] Raport SMS: brak odpowiedzi zadania danych H7");
		Simcom_QueueSms(sender, "Brak aktualnych odczytow H7.", 0);
		return;
	}

	const char *label = temperatures_only ? "111 RapTe" : "111 Rap";
	char reply[161];
	size_t header_length = (size_t)snprintf(reply, sizeof reply, "%s:", label);
	size_t used = header_length;
	for (unsigned i = 0; i < HTTP_LCD_PORTS; ++i)
	{
		const HTTP_LCDPort *port = &data->ports[i];
		if (port->mode == HTTP_MODE_DISABLED ||
		    (temperatures_only && !Simcom_IsTemperatureMode(port->mode)))
			continue;
		char row[16];
		int length = snprintf(row, sizeof row, "\r\n%02u:%.8s", i + 1U, port->value[0]);
		if (used + (size_t)length >= sizeof reply)
		{
			if (Simcom_QueueSms(sender, reply, 0) != pdPASS)
				break;
			used = header_length;
		}
		memcpy(reply + used, row, (size_t)length + 1U);
		used += (size_t)length;
	}
	if (used == header_length)
		Simcom_QueueSms(sender, "Brak aktywnych portow w raporcie.", 0);
	else
		Simcom_QueueSms(sender, reply, 0);
	vPortFree(data);
}

static void Simcom_HandleSmsCommand(const char *header, const char *body)
{
	char sender[17];
	if (strncmp(body, "111 ", 4))
		return;
	if (!Simcom_SmsSender(header, sender))
	{
		DbgDma(1, "\r\n[GSM] Polecenie SMS: nadawca bez uprawnien");
		return;
	}
	DbgDma(1, "\r\n[GSM] Polecenie SMS: nadawca uprawniony");
	unsigned humidity = 1;
	unsigned port = Simcom_SmsPort(body, "111 Rh", HTTP_SENSOR_PORT_COUNT);
	if (!port)
	{
		humidity = 0;
		port = Simcom_SmsPort(body, "111 T", HTTP_SENSOR_PORT_COUNT);
	}
	if (port)
		Simcom_SmsThresholds(sender, port, humidity);
	else if (!strncmp(body, "111 RapTe", sizeof "111 RapTe" - 1U))
		Simcom_SmsReport(sender, 1);
	else if (!strncmp(body, "111 Rap", sizeof "111 Rap" - 1U))
		Simcom_SmsReport(sender, 0);
	else
	{
		/* Show the first bytes after "111 " even if the SMS text log was lost. */
		const unsigned char *command = (const unsigned char *)body + 4;
		char hex[25];
		static const char digits[] = "0123456789ABCDEF";
		size_t count = 0;
		while (count < 8U && command[count])
		{
			hex[3U * count] = digits[command[count] >> 4];
			hex[3U * count + 1U] = digits[command[count] & 15U];
			hex[3U * count + 2U] = ' ';
			++count;
		}
		hex[count ? 3U * count - 1U : 0U] = '\0';
		DbgVarDma(1, 128, "\r\n[GSM] Nieznane polecenie SMS: %u B po prefiksie, HEX: %s",
		          (unsigned)strlen((const char *)command), hex);
		Simcom_QueueSms(sender, "Polecenie niedostepne w H7.", 0);
	}
}

__weak void GSM_A7672E_OnLine(const char *line) { (void)line; }
__weak void GSM_A7672E_OnSms(const char *header, const char *body) { (void)header; (void)body; }
__weak void GSM_A7672E_OnResult(uint32_t tag, int result) { (void)tag; (void)result; }

static int A7672E_DataStart(SimcomLink *link)
{
	int result = Simcom_DataExchange(link, "AT+CIPMODE=0", NULL, 0, 5000U, NULL);
	if (result == A7672E_OK)
		result = Simcom_DataExchange(link, "AT+CIPRXGET=1", NULL, 0, 5000U, NULL);
	if (result == A7672E_OK)
		result = Simcom_DataExchange(link, "AT+NETOPEN", NULL, 0, 80000U, "+NETOPEN:");
	return result;
}

static int A7672E_DataOpen(SimcomLink *link, const char *host, uint16_t port)
{
	char command[192];
	snprintf(command, sizeof command, "AT+CIPOPEN=0,\"TCP\",\"%s\",%u",
	         host, (unsigned)port);
	return Simcom_DataExchange(link, command, NULL, 0, 75000U, "+CIPOPEN:");
}

static int A7672E_DataSend(SimcomLink *link, const uint8_t *data, size_t length)
{
	char command[32];
	snprintf(command, sizeof command, "AT+CIPSEND=0,%u", (unsigned)length);
	return Simcom_DataExchange(link, command, data, length, 60000U, "+CIPSEND:");
}

static int A7672E_DataStop(SimcomLink *link)
{
	Simcom_DataExchange(link, "AT+CIPCLOSE=0", NULL, 0, 15000U, NULL);
	return Simcom_DataExchange(link, "AT+NETCLOSE", NULL, 0, 30000U, "+NETCLOSE:");
}

static const SimcomProfile profile = {
	.name = "A7672E",
	.voice_supported = 1,
	.data_start = A7672E_DataStart,
	.data_open = A7672E_DataOpen,
	.data_send = A7672E_DataSend,
	.data_stop = A7672E_DataStop,
	.on_line = GSM_A7672E_OnLine,
	.on_sms = GSM_A7672E_OnSms,
	.on_result = GSM_A7672E_OnResult
};

BaseType_t GSM_A7672E_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin)
{
	return Simcom_Start(&profile, uart, power_port, power_pin);
}

BaseType_t GSM_A7672E_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_QueueCommand(command, timeout_ms, tag);
}

BaseType_t GSM_A7672E_SetSmsNumber(const char *number)
{
	return Simcom_SetSmsNumber(number);
}

BaseType_t GSM_A7672E_QueueSms(const char *number, const char *text, uint32_t tag)
{
	return Simcom_QueueSms(number, text, tag);
}

BaseType_t GSM_A7672E_QueuePromptCommand(const char *command, const uint8_t *payload, size_t length, uint32_t timeout_ms, uint32_t tag)
{
	return Simcom_QueuePromptCommand(command, payload, length, timeout_ms, tag);
}

BaseType_t GSM_A7672E_QueueDeleteSms(unsigned index, uint32_t tag)
{
	return Simcom_QueueDeleteSms(index, tag);
}

BaseType_t GSM_A7672E_QueueSimPin(const char *pin, uint32_t tag)
{
	return Simcom_QueueSimPin(pin, tag);
}

BaseType_t GSM_A7672E_QueueDial(const char *number, uint32_t tag)
{
	return Simcom_QueueDial(number, tag);
}

BaseType_t GSM_A7672E_QueueHangup(uint32_t tag)
{
	return Simcom_QueueHangup(tag);
}

BaseType_t GSM_A7672E_QueueGprsStart(const char *apn, const char *user, const char *password, uint32_t tag)
{
	return Simcom_QueueGprsStart(apn, user, password, tag);
}

BaseType_t GSM_A7672E_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag)
{
	return Simcom_QueueGprsOpen(host, port, tag);
}

BaseType_t GSM_A7672E_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag)
{
	return Simcom_QueueGprsSend(data, length, tag);
}

BaseType_t GSM_A7672E_QueueGprsStop(uint32_t tag)
{
	return Simcom_QueueGprsStop(tag);
}
