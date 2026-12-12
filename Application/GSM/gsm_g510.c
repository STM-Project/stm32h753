#include "gsm.h"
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
#define G510_POWER_ON_LEVEL GPIO_PIN_SET
#define G510_QUEUE_LENGTH 4
#define G510_COMMAND_MAX 192
#define G510_PAYLOAD_MAX 512
#define G510_LINE_MAX 544
#define G510_RX_DMA_SIZE 8192U
#define G510_CACHE_LINE 32U
#define G510_INIT_TIMEOUT 2000U
#define G510_REGISTRATION_PERIOD 5000U

__weak void GSM_G510_OnLine(const char *line) { (void)line; }
__weak void GSM_G510_OnSms(const char *header, const char *body) { (void)header; (void)body; }
__weak void GSM_G510_OnResult(uint32_t tag, int result) { (void)tag; (void)result; }

enum G510RequestKind { G510_COMMAND, G510_GPRS_ACTIVATE, G510_SMS_READ };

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
	int overflow, pending_sms, sim_ready;
	int registered, searching, registration_denied, ceer_pending, sim_number_checked;
} G510Parser;

enum G510Event { G510_NO_EVENT, G510_LINE, G510_PROMPT, G510_UART_ERROR };

static TaskHandle_t gsmTask;
static QueueHandle_t gsmQueue;
static StaticQueue_t gsmQueueControl;
static uint8_t gsmQueueStorage[G510_QUEUE_LENGTH * sizeof(G510Request)]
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
static uint8_t gsmRxDma[G510_RX_DMA_SIZE]
	__attribute__((section(".d2_data"), aligned(G510_CACHE_LINE)));
static uint8_t gsmTxDma[G510_PAYLOAD_MAX]
	__attribute__((section(".d2_data"), aligned(G510_CACHE_LINE)));
static volatile uint32_t gsmRxWraps, gsmDmaError;
static volatile uint8_t gsmTxDone;
static uint32_t gsmRxConsumed;

void GSM_G510_DmaRxComplete(UART_HandleTypeDef *uart)
{
	if (uart == gsmConfig.uart)
		++gsmRxWraps;
}

static void G510_WakeFromISR(void)
{
	BaseType_t woken = pdFALSE;
	if (gsmTask)
	{
		vTaskNotifyGiveFromISR(gsmTask, &woken);
		portYIELD_FROM_ISR(woken);
	}
}

void GSM_G510_DmaTxComplete(UART_HandleTypeDef *uart)
{
	if (uart != gsmConfig.uart)
		return;
	gsmTxDone = 1;
	G510_WakeFromISR();
}

void GSM_G510_DmaError(UART_HandleTypeDef *uart)
{
	if (uart != gsmConfig.uart)
		return;
	gsmDmaError |= HAL_UART_GetError(uart);
	G510_WakeFromISR();
}

static HAL_StatusTypeDef G510_StartRxDma(UART_HandleTypeDef *uart)
{
	taskENTER_CRITICAL();
	gsmRxWraps = gsmRxConsumed = 0;
	gsmDmaError = 0;
	SCB_InvalidateDCache_by_Addr((uint32_t *)gsmRxDma, sizeof gsmRxDma);
	HAL_StatusTypeDef status = HAL_UART_Receive_DMA(uart, gsmRxDma, sizeof gsmRxDma);
	/* TC counts full turns. Short replies are drained on the next task tick. */
	if (status == HAL_OK)
		__HAL_DMA_DISABLE_IT(uart->hdmarx, DMA_IT_HT);
	taskEXIT_CRITICAL();
	return status;
}

static uint32_t G510_RxProduced(DMA_HandleTypeDef *dma)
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
		return (turns + 1U) * G510_RX_DMA_SIZE +
		       (remaining ? G510_RX_DMA_SIZE - remaining : 0U);
	return turns * G510_RX_DMA_SIZE + G510_RX_DMA_SIZE - remaining;
}

static int G510_TransmitDma(UART_HandleTypeDef *uart, const uint8_t *bytes,
                            uint16_t length, uint32_t timeout_ms)
{
	if (uart->gState != HAL_UART_STATE_READY ||
	    HAL_DMA_GetState(uart->hdmatx) != HAL_DMA_STATE_READY)
		return 0;
	memcpy(gsmTxDma, bytes, length);
	size_t clean = (length + G510_CACHE_LINE - 1U) & ~(G510_CACHE_LINE - 1U);
	SCB_CleanDCache_by_Addr((uint32_t *)gsmTxDma, (int32_t)clean);
	gsmTxDone = 0;
	if (HAL_UART_Transmit_DMA(uart, gsmTxDma, length) != HAL_OK)
		return 0;

	TickType_t started = xTaskGetTickCount();
	TickType_t timeout = pdMS_TO_TICKS(timeout_ms);
	while (!gsmTxDone && !gsmDmaError)
	{
		TickType_t elapsed = xTaskGetTickCount() - started;
		if (elapsed >= timeout)
			break;
		ulTaskNotifyTake(pdTRUE, timeout - elapsed);
	}
	if (gsmTxDone && !gsmDmaError)
		return 1;
	HAL_UART_AbortTransmit(uart);
	return 0;
}

static void G510_HandleSmsCommand(const char *header, const char *body);
static BaseType_t G510_Queue(enum G510RequestKind kind, const char *command,
                            const uint8_t *payload, size_t length,
                            uint32_t timeout_ms, uint32_t tag);

static void G510_QueueStoredSms(const char *line)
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
	if (G510_Queue(G510_SMS_READ, command, (const uint8_t *)storage,
	               sizeof storage, G510_INIT_TIMEOUT, 0) != pdPASS)
		DbgDma(1, "\r\n[GSM] SMS: kolejka pelna, wiadomosc pozostala w pamieci");
}


static void G510_LogText(const char *label, const char *text, size_t length)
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

static void G510_LogLine(const char *line)
{
	/* Log modem state and protocol events. Arbitrary command echoes and
	 * TCP payloads may contain credentials, so log their length only.
	 */
	static const char *const prefixes[] = {
		"+CPIN:", "+CREG:", "+COPS:", "+CSQ:", "+CCLK:",
		"+CMGS:", "+CMTI:", "+CNMI:", "+CPMS:", "+CDS:", "+CLIP:", "+CUSD:",
		"+CEER:", "+CME ERROR:", "+CMS ERROR:",
		"+MIPCALL:", "+MIPOPEN:", "+MIPSEND:", "+MIPCLOSE:", "+MIPSTAT:",
		"OK", "ERROR", "RING", "NO CARRIER", "BUSY", "NO ANSWER", "SIM READY"
	};
	for (unsigned i = 0; i < sizeof prefixes / sizeof prefixes[0]; ++i)
	{
		const char *prefix = prefixes[i];
		if ((prefix[0] == '+' && !strncmp(line, prefix, strlen(prefix))) ||
		    !strcmp(line, prefix))
		{
			G510_LogText("RX", line, strlen(line));
			return;
		}
	}
	DbgVarDma(1, 96, "\r\n[GSM] RX: %u bajtow danych modemu", (unsigned)strlen(line));
}

static void G510_EnablePower(GPIO_TypeDef *port, uint16_t pin)
{
	HAL_GPIO_WritePin(port, pin, G510_POWER_ON_LEVEL);
}

/* Read short, bounded UART intervals. The parser is shared by idle polling
 * and active transactions, so unsolicited responses keep their boundaries.
 */
static enum G510Event G510_Read(UART_HandleTypeDef *uart, G510Parser *parser, int waiting_prompt)
{
	if (gsmDmaError)
		return G510_UART_ERROR;

	uint32_t produced = G510_RxProduced(uart->hdmarx);
	uint32_t available = produced - gsmRxConsumed;
	if (!available)
	{
		vTaskDelay(1);
		return G510_NO_EVENT;
	}
	uint8_t byte = 0;
	if (available <= G510_RX_DMA_SIZE)
	{
		size_t index = gsmRxConsumed & (G510_RX_DMA_SIZE - 1U);
		SCB_InvalidateDCache_by_Addr((uint32_t *)&gsmRxDma[index & ~(G510_CACHE_LINE - 1U)], G510_CACHE_LINE);
		byte = ((volatile uint8_t *)gsmRxDma)[index];
		produced = G510_RxProduced(uart->hdmarx);
		available = produced - gsmRxConsumed;
	}
	if (available > G510_RX_DMA_SIZE)
	{
		DbgVarDma(1, 128, "\r\n[GSM] RX DMA: bufor przepelniony (oczekuje %u B)", (unsigned)available);
		gsmRxConsumed = produced;
		parser->length = 0;
		parser->overflow = 1;
		parser->pending_sms = 0;
		return G510_UART_ERROR;
	}
	++gsmRxConsumed;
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
			G510_LogText("SMS odebrany", parser->line, strlen(parser->line));
			G510_HandleSmsCommand(parser->sms_header, parser->line);
			GSM_G510_OnSms(parser->sms_header, parser->line);
			return G510_NO_EVENT;
		}
	}
	char *line = parser->line;
	while (*line == ' ')
		++line;
	if (line != parser->line)
		memmove(parser->line, line, strlen(line) + 1U);
	if (!strncmp(parser->line, "+CMTI:", 6))
		G510_QueueStoredSms(parser->line);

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
		G510_LogText("SMS naglowek", parser->sms_header, strlen(parser->sms_header));
		parser->sms_started = HAL_GetTick();
		parser->pending_sms = 1;
		return G510_NO_EVENT;
	}
	GSM_SimNumberCapture(parser->line);
	if (!strncmp(parser->line, "+CPIN:", 6))
		parser->sim_ready = !strcmp(parser->line, "+CPIN: READY");
	if (!strncmp(parser->line, "+CREG:", 6))
	{
		unsigned mode, status;
		/* Read responses include <n>,<stat>; notifications can omit <n>. */
		if (sscanf(parser->line, "+CREG: %u , %u", &mode, &status) != 2 &&
		    sscanf(parser->line, "+CREG: %u", &status) != 1)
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
	size_t name_length = strcspn(command, "=?; 0123456789");
	char name[32];
	if (name_length >= sizeof name)
		name_length = sizeof name - 1U;
	memcpy(name, command, name_length);
	name[name_length] = 0;
	DbgVarDma(1, 96, "\r\n[GSM] TX AT: %s%s", name, command[name_length] == '?' ? "?" : "");
	if (!G510_TransmitDma(uart, (const uint8_t *)wire, (uint16_t)count, 200))
	{
		DbgDma(1, "\r\n[GSM] USART1 TX: blad wysylania komendy");
		return G510_IO_ERROR;
	}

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
			DbgVarDma(1, 96, "\r\n[GSM] %s: otrzymano >, wysylam %u B", name, (unsigned)length);
			if (!G510_TransmitDma(uart, payload, (uint16_t)length, 500))
			{
				DbgDma(1, "\r\n[GSM] USART1 TX: blad wysylania danych");
				return G510_IO_ERROR;
			}
			waiting_prompt = 0;
		}
		if (event != G510_LINE)
			continue;
		/* Do not forward echoes of SIM PIN and GPRS credentials. */
		if (!strcmp(parser->line, command))
			continue;
		G510_LogLine(parser->line);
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
	DbgVarDma(1, 96, "\r\n[GSM] %s: timeout po %u ms", name, (unsigned)timeout_ms);
	return G510_TIMEOUT;
}

static int G510_PrepareSim(UART_HandleTypeDef *uart, G510Parser *parser)
{
	/* Leave SIM PIN entry to an explicit command from the application. */
	static const char *const required[] = { "AT", "ATE0", "AT+CPIN?" };
	parser->sim_ready = 0;
	parser->sim_number_checked = 0;
	GSM_SimNumberClear();
	for (unsigned i = 0; i < sizeof required / sizeof required[0]; ++i)
	{
		const char *command = required[i];
		int result = G510_Exchange(uart, parser, command, NULL, 0, G510_INIT_TIMEOUT, NULL);
		if (result != G510_OK)
			return result;
	}
	if (!parser->sim_ready)
	{
		DbgDma(1, "\r\n[GSM] Czekam na gotowosc SIM. Sprawdz odpowiedz CPIN.");
		return G510_ERROR;
	}
	return G510_OK;
}

static int G510_ConfigureRegisteredModem(UART_HandleTypeDef *uart, G510Parser *parser)
{
	/* Fibocom configuration from Sandwitch, with inbox entries retained. */
	static const char *const required[] = { "AT+CMGF=1", "AT+CNMI=2,2,0,1", "AT+CLIP=1" };
	for (unsigned i = 0; i < sizeof required / sizeof required[0]; ++i)
	{
		int result = G510_Exchange(uart, parser, required[i], NULL, 0, G510_INIT_TIMEOUT, NULL);
		if (result != G510_OK)
			return result;
	}
	static const char *const optional[] = {
		"AT+COPS?", "AT+CSMP=49,167", "AT+CSQ", "AT+CCLK?"
	};
	for (unsigned i = 0; i < sizeof optional / sizeof optional[0]; ++i)
		G510_Exchange(uart, parser, optional[i], NULL, 0, G510_INIT_TIMEOUT, NULL);
	return G510_OK;
}

static int G510_ProcessRequest(UART_HandleTypeDef *uart, G510Parser *parser,
                              const G510Request *request)
{
	if (request->kind == G510_SMS_READ)
	{
		char select_storage[20];
		snprintf(select_storage, sizeof select_storage, "AT+CPMS=\"%s\"",
		         (const char *)request->payload);
		int result = G510_Exchange(uart, parser, select_storage, NULL, 0,
		                           G510_INIT_TIMEOUT, NULL);
		if (result == G510_OK)
			result = G510_Exchange(uart, parser, request->command, NULL, 0,
			                       request->timeout_ms, NULL);
		return result;
	}
	if (request->kind == G510_GPRS_ACTIVATE)
	{
		DbgDma(1, "\r\n[GSM] GPRS: aktywacja sesji, czekam na +MIPCALL");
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
	(void)argument;
	UART_HandleTypeDef *uart = gsmConfig.uart;
	G510Parser parser = { 0 };
	G510Request request;
	uint32_t last_poll = HAL_GetTick() - G510_REGISTRATION_PERIOD;
	int sim_ready = 0, configured = 0;
	DbgVarDma(1, 144, "\r\n[GSM] Start G510: USART1 %u b/s, PWR maska=0x%04X, stan=%u",
	          (unsigned)uart->Init.BaudRate, (unsigned)gsmConfig.power_pin, (unsigned)G510_POWER_ON_LEVEL);
	while (G510_StartRxDma(uart) != HAL_OK)
	{
		DbgDma(1, "\r\n[GSM] Nie uruchomiono RX DMA, ponawiam");
		vTaskDelay(pdMS_TO_TICKS(500));
	}
	DbgDma(1, "\r\n[GSM] USART1: RX DMA Circular 8192 B, TX DMA Normal");
	G510_EnablePower(gsmConfig.power_port, gsmConfig.power_pin);
	DbgDma(1, "\r\n[GSM] PWR wlaczone, czekam 500 ms");
	vTaskDelay(pdMS_TO_TICKS(500));

	for (;;)
	{
		if (gsmDmaError)
		{
			DbgVarDma(1, 112, "\r\n[GSM] USART1 DMA blad=0x%08X, wznawiam RX",
			          (unsigned)gsmDmaError);
			if (HAL_UART_AbortReceive(uart) != HAL_OK || G510_StartRxDma(uart) != HAL_OK)
			{
				gsmDmaError |= HAL_UART_ERROR_DMA;
				vTaskDelay(pdMS_TO_TICKS(500));
				continue;
			}
			memset(&parser, 0, sizeof parser);
			sim_ready = configured = 0;
		}
		if (parser.ceer_pending)
		{
			parser.ceer_pending = 0;
			DbgDma(1, "\r\n[GSM] Odmowa rejestracji, sprawdzam AT+CEER");
			int result = G510_Exchange(uart, &parser, "AT+CEER", NULL, 0,
			                           G510_INIT_TIMEOUT, "+CEER:");
			if (result != G510_OK)
				DbgVarDma(1, 120, "\r\n[GSM] CEER: brak raportu, wynik=%d", result);
			if (!gsmDmaError)
			{
				result = G510_Exchange(uart, &parser, "AT+CSQ", NULL, 0,
				                       G510_INIT_TIMEOUT, "+CSQ:");
				if (result != G510_OK)
					DbgVarDma(1, 120, "\r\n[GSM] CSQ po odmowie: brak pomiaru, wynik=%d", result);
			}
		}
		else if (xQueueReceive(gsmQueue, &request, 0) == pdPASS)
		{
			int result = G510_ProcessRequest(uart, &parser, &request);
			if (result == G510_IO_ERROR || result == G510_TIMEOUT)
				sim_ready = configured = 0;
			const char *kind = !strncmp(request.command, "AT+CMGS=", 8) ? "SMS wysylka" :
			                   !strncmp(request.command, "AT+MIP", 6) ? "GPRS" : "AT";
			DbgVarDma(1, 128, "\r\n[GSM] %s: %s, wynik=%d tag=%u",
			          kind, result == G510_OK ? "OK" : "BLAD", result, (unsigned)request.tag);
			GSM_G510_OnResult(request.tag, result);
		}
		else if ((uint32_t)(HAL_GetTick() - last_poll) >= G510_REGISTRATION_PERIOD)
		{
			if (!sim_ready)
			{
				DbgDma(1, "\r\n[GSM] Inicjalizacja: AT i sprawdzenie SIM");
				sim_ready = G510_PrepareSim(uart, &parser) == G510_OK;
			}
			if (sim_ready &&
			    G510_Exchange(uart, &parser, "AT+CREG?", NULL, 0, G510_INIT_TIMEOUT, "+CREG:") == G510_OK &&
			    !parser.ceer_pending)
			{
				if (parser.searching)
					G510_Exchange(uart, &parser, "AT+CSQ", NULL, 0, G510_INIT_TIMEOUT, "+CSQ:");
				else if (parser.registered && !configured)
				{
					configured = G510_ConfigureRegisteredModem(uart, &parser) == G510_OK;
					DbgDma(1, configured ? "\r\n[GSM] Zarejestrowany, odbior SMS gotowy" :
					                       "\r\n[GSM] Blad konfiguracji SMS, ponowie probe");
				}
				if (!parser.sim_number_checked && !parser.ceer_pending)
				{
					parser.sim_number_checked = 1;
					G510_Exchange(uart, &parser, "AT+CNUM", NULL, 0, G510_INIT_TIMEOUT, NULL);
				}
			}
			last_poll = HAL_GetTick();
		}
		else
		{
			enum G510Event event = G510_Read(uart, &parser, 0);
			if (event == G510_LINE)
			{
				G510_LogLine(parser.line);
				GSM_G510_OnLine(parser.line);
			}
			else if (event == G510_UART_ERROR)
				vTaskDelay(1);
		}
	}
}

BaseType_t GSM_G510_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin)
{
	if (!power_port || !power_pin || (power_pin & (power_pin - 1U)) ||
	    !uart || uart->Instance != USART1 ||
	    HAL_UART_GetState(uart) != HAL_UART_STATE_READY ||
	    !uart->hdmarx || uart->hdmarx->Init.Mode != DMA_CIRCULAR ||
	    !uart->hdmatx || uart->hdmatx->Init.Mode != DMA_NORMAL)
		return pdFAIL;
	if (gsmStarted)
		return pdPASS;
	if (!gsmQueue)
		gsmQueue = xQueueCreateStatic(G510_QUEUE_LENGTH, sizeof(G510Request),
		                             gsmQueueStorage, &gsmQueueControl);
	if (!gsmQueue)
		return pdFAIL;
	gsmConfig.uart = uart;
	gsmConfig.power_port = power_port;
	gsmConfig.power_pin = power_pin;
	BaseType_t result = xTaskCreate(G510_Task, "GSM G510", 1536, NULL,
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
	BaseType_t result = GSM_G510_QueuePromptCommand(command, payload, length + 1U, 60000U, tag);
	DbgVarDma(1, 128, "\r\n[GSM] SMS do %s: %s, %u B, tag=%u", number,
	          result == pdPASS ? "w kolejce" : "odrzucony przez kolejke",
	          (unsigned)length, (unsigned)tag);
	return result;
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

BaseType_t GSM_G510_SetSmsNumber(const char *number)
{
	if (number && !G510_IsPhoneNumber(number))
		return pdFAIL;
	char authorized[sizeof gsmSmsNumber] = { 0 };
	if (number)
		strcpy(authorized, number);
	taskENTER_CRITICAL();
	memcpy(gsmSmsNumber, authorized, sizeof gsmSmsNumber);
	taskEXIT_CRITICAL();
	return pdPASS;
}

static int G510_SmsSender(const char *header, char sender[17])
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
	if (!G510_IsPhoneNumber(sender))
		return 0;
	taskENTER_CRITICAL();
	int authorized = !strcmp(sender, gsmSmsNumber);
	taskEXIT_CRITICAL();
	return authorized;
}

/* Read one complete port number before ignoring any suffix. */
static unsigned G510_SmsPort(const char *text, const char *prefix, unsigned limit)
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

static void G510_FormatTenths(char out[9], int16_t value)
{
	unsigned magnitude = (unsigned)(value < 0 ? -value : value);
	snprintf(out, 9, "%s%u.%u", value < 0 ? "-" : "", magnitude / 10U, magnitude % 10U);
}

static void G510_SmsThresholds(const char *sender, unsigned port, unsigned humidity)
{
	HttpSensorSettings values[2];
	if (!HTTP_SensorLCDRead(port, values))
	{
		GSM_G510_QueueSms(sender, "Ustawienia czujnika jeszcze niedostepne.", 0);
		return;
	}
	const HttpSensorSettings *v = &values[humidity];
	char max1[9], max2[9], min1[9], min2[9], hist[9], correction[9];
	G510_FormatTenths(max1, v->max1);
	G510_FormatTenths(max2, v->max2);
	G510_FormatTenths(min1, v->min1);
	G510_FormatTenths(min2, v->min2);
	G510_FormatTenths(hist, v->hysteresis);
	G510_FormatTenths(correction, v->correction);
	char reply[161];
	snprintf(reply, sizeof reply,
	         "111 %s%hu:\r\nNazwa: %.30s\r\nPmax1: %.7s\r\nPmax2: %.7s\r\nPmin1: %.7s\r\nPmin2: %.7s\r\nHist: %.7s\r\nKorekt: %.7s\r\nZwlok: %02u:%02u",
	         humidity ? "Rh" : "T", (unsigned short)port, v->name, max1, max2, min1, min2, hist, correction,
	         (unsigned)v->delay_seconds / 60U, (unsigned)v->delay_seconds % 60U);
	GSM_G510_QueueSms(sender, reply, 0);
}

static int G510_IsTemperatureMode(unsigned mode)
{
	return mode == HTTP_MODE_TEMP || mode == HTTP_MODE_TEMP_RHU || mode == HTTP_MODE_PT1000;
}

/* Read the same immutable status snapshot as the H7 display. Send at most
 * three compact SMS messages instead of truncating the 33-port report.
 */
static void G510_SmsReport(const char *sender, int temperatures_only)
{
	HTTP_LCDPanelData *data = pvPortMalloc(sizeof *data);
	if (!data)
	{
		DbgDma(1, "\r\n[GSM] Raport SMS: brak pamieci na odczyty H7");
		GSM_G510_QueueSms(sender, "Brak pamieci na raport H7.", 0);
		return;
	}
	if (!HTTP_LCDPanelReadFresh(data))
	{
		vPortFree(data);
		DbgDma(1, "\r\n[GSM] Raport SMS: brak odpowiedzi zadania danych H7");
		GSM_G510_QueueSms(sender, "Brak aktualnych odczytow H7.", 0);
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
		    (temperatures_only && !G510_IsTemperatureMode(port->mode)))
			continue;
		char row[16];
		int length = snprintf(row, sizeof row, "\r\n%02u:%.8s", i + 1U, port->value[0]);
		if (used + (size_t)length >= sizeof reply)
		{
			if (GSM_G510_QueueSms(sender, reply, 0) != pdPASS)
				break;
			used = header_length;
		}
		memcpy(reply + used, row, (size_t)length + 1U);
		used += (size_t)length;
	}
	if (used == header_length)
		GSM_G510_QueueSms(sender, "Brak aktywnych portow w raporcie.", 0);
	else
		GSM_G510_QueueSms(sender, reply, 0);
	vPortFree(data);
}

static void G510_HandleSmsCommand(const char *header, const char *body)
{
	char sender[17];
	if (strncmp(body, "111 ", 4))
		return;
	if (!G510_SmsSender(header, sender))
	{
		DbgDma(1, "\r\n[GSM] Polecenie SMS: nadawca bez uprawnien");
		return;
	}
	DbgDma(1, "\r\n[GSM] Polecenie SMS: nadawca uprawniony");
	unsigned humidity = 1;
	unsigned port = G510_SmsPort(body, "111 Rh", HTTP_SENSOR_PORT_COUNT);
	if (!port)
	{
		humidity = 0;
		port = G510_SmsPort(body, "111 T", HTTP_SENSOR_PORT_COUNT);
	}
	if (port)
		G510_SmsThresholds(sender, port, humidity);
	else if (!strncmp(body, "111 RapTe", sizeof "111 RapTe" - 1U))
		G510_SmsReport(sender, 1);
	else if (!strncmp(body, "111 Rap", sizeof "111 Rap" - 1U))
		G510_SmsReport(sender, 0);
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
		GSM_G510_QueueSms(sender, "Polecenie niedostepne w H7.", 0);
	}
}
