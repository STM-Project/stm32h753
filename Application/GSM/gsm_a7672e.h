#ifndef APPLICATION_GSM_A7672E_H
#define APPLICATION_GSM_A7672E_H

#include <stddef.h>
#include <stdint.h>
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { A7672E_OK = 0, A7672E_ERROR = -1, A7672E_TIMEOUT = -2, A7672E_IO_ERROR = -3 };

/* Select only one driver for USART1. Start after CubeMX initializes USART1
 * (circular DMA RX, normal DMA TX) and an external active-high supply enable.
 * Direct PWRKEY wiring requires a suitable board interface.
 * Returns pdPASS when the task was created or is already running.
 */
BaseType_t GSM_A7672E_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin);
/* Queue calls copy their inputs. pdPASS confirms enqueueing.
 * GSM_A7672E_OnResult reports completion with the supplied tag.
 */
BaseType_t GSM_A7672E_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag);
/* Set the one sender allowed to use built-in Sandwitch SMS commands.
 * Use the exact number returned in +CMT (normally +country code and digits).
 * Pass NULL to disable automatic replies.
 */
BaseType_t GSM_A7672E_SetSmsNumber(const char *number);
BaseType_t GSM_A7672E_QueueSms(const char *number, const char *text, uint32_t tag);
BaseType_t GSM_A7672E_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag);

BaseType_t GSM_A7672E_QueueDeleteSms(unsigned index, uint32_t tag);
BaseType_t GSM_A7672E_QueueSimPin(const char *pin, uint32_t tag);
BaseType_t GSM_A7672E_QueueDial(const char *number, uint32_t tag);
BaseType_t GSM_A7672E_QueueHangup(uint32_t tag);
/* Legacy API name: activates packet data on the selected radio technology. */
BaseType_t GSM_A7672E_QueueGprsStart(const char *apn, const char *user,
                                  const char *password, uint32_t tag);
BaseType_t GSM_A7672E_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag);
BaseType_t GSM_A7672E_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag);
BaseType_t GSM_A7672E_QueueGprsStop(uint32_t tag);

/* Callbacks execute in the GSM task. Copy strings before returning.
 * A +CMT header/body is delivered separately from AT command responses.
 * Authentication of SMS commands and alarm routing belong to the caller.
 */
void GSM_A7672E_OnLine(const char *line);
void GSM_A7672E_OnSms(const char *header, const char *body);
void GSM_A7672E_OnResult(uint32_t tag, int result);

/* Shared implementation interface for gsm_sim7022.c. */
typedef struct SimcomLink SimcomLink;
typedef struct
{
	const char *name;
	int voice_supported;
	int (*data_start)(SimcomLink *link);
	int (*data_open)(SimcomLink *link, const char *host, uint16_t port);
	int (*data_send)(SimcomLink *link, const uint8_t *data, size_t length);
	int (*data_stop)(SimcomLink *link);
	void (*on_line)(const char *line);
	void (*on_sms)(const char *header, const char *body);
	void (*on_result)(uint32_t tag, int result);
} SimcomProfile;
BaseType_t Simcom_Start(const SimcomProfile *profile, UART_HandleTypeDef *uart,
                        GPIO_TypeDef *power_port, uint16_t power_pin);
BaseType_t Simcom_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag);
BaseType_t Simcom_SetSmsNumber(const char *number);
BaseType_t Simcom_QueueSms(const char *number, const char *text, uint32_t tag);
BaseType_t Simcom_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag);
BaseType_t Simcom_QueueDeleteSms(unsigned index, uint32_t tag);
BaseType_t Simcom_QueueSimPin(const char *pin, uint32_t tag);
BaseType_t Simcom_QueueDial(const char *number, uint32_t tag);
BaseType_t Simcom_QueueHangup(uint32_t tag);
BaseType_t Simcom_QueueGprsStart(const char *apn, const char *user,
                                  const char *password, uint32_t tag);
BaseType_t Simcom_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag);
BaseType_t Simcom_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag);
BaseType_t Simcom_QueueGprsStop(uint32_t tag);
int Simcom_DataExchange(SimcomLink *link, const char *command, const uint8_t *payload,
                       size_t length, uint32_t timeout_ms, const char *expected_prefix);
int Simcom_Socket(const SimcomLink *link);
void Simcom_SetSocket(SimcomLink *link, int socket);

#ifdef __cplusplus
}
#endif

#endif
