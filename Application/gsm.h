#ifndef APPLICATION_GSM_H
#define APPLICATION_GSM_H

#include <stddef.h>
#include <stdint.h>
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { G510_OK = 0, G510_ERROR = -1, G510_TIMEOUT = -2, G510_IO_ERROR = -3 };

/* Start from task context after CubeMX initializes USART1 and the PWR GPIO output.
 * Returns pdPASS when the task was created or is already running.
 */
BaseType_t GSM_G510_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin);
/* Queue calls copy their inputs. pdPASS confirms enqueueing.
 * GSM_G510_OnResult reports completion with the supplied tag.
 */
BaseType_t GSM_G510_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag);
/* Set the one sender allowed to use built-in Sandwitch SMS commands.
 * Use the exact number returned in +CMT (normally +country code and digits).
 * Pass NULL to disable automatic replies.
 */
BaseType_t GSM_G510_SetSmsNumber(const char *number);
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

/* Called by the HAL USART1 callbacks from interrupt context. */
void GSM_G510_DmaRxComplete(UART_HandleTypeDef *uart);
void GSM_G510_DmaTxComplete(UART_HandleTypeDef *uart);
void GSM_G510_DmaError(UART_HandleTypeDef *uart);

#ifdef __cplusplus
}
#endif

#endif
