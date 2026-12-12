#ifndef APPLICATION_GSM_SIM7022_H
#define APPLICATION_GSM_SIM7022_H

#include <stddef.h>
#include <stdint.h>
#include "stm32h7xx_hal.h"
#include "FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

enum { SIM7022_OK = 0, SIM7022_ERROR = -1, SIM7022_TIMEOUT = -2, SIM7022_IO_ERROR = -3 };

/* Select only one driver for USART1. Start after CubeMX initializes USART1
 * (circular DMA RX, normal DMA TX) and an external active-high supply enable.
 * Direct PWRKEY wiring requires a suitable board interface.
 * Returns pdPASS when the task was created or is already running.
 */
BaseType_t GSM_SIM7022_Start(UART_HandleTypeDef *uart, GPIO_TypeDef *power_port, uint16_t power_pin);
/* Queue calls copy their inputs. pdPASS confirms enqueueing.
 * GSM_SIM7022_OnResult reports completion with the supplied tag.
 */
BaseType_t GSM_SIM7022_QueueCommand(const char *command, uint32_t timeout_ms, uint32_t tag);
/* Set the one sender allowed to use built-in Sandwitch SMS commands.
 * Use the exact number returned in +CMT (normally +country code and digits).
 * Pass NULL to disable automatic replies.
 */
BaseType_t GSM_SIM7022_SetSmsNumber(const char *number);
BaseType_t GSM_SIM7022_QueueSms(const char *number, const char *text, uint32_t tag);
BaseType_t GSM_SIM7022_QueuePromptCommand(const char *command, const uint8_t *payload,
                                     size_t length, uint32_t timeout_ms, uint32_t tag);

BaseType_t GSM_SIM7022_QueueDeleteSms(unsigned index, uint32_t tag);
BaseType_t GSM_SIM7022_QueueSimPin(const char *pin, uint32_t tag);
/* NB-IoT has no voice service. These calls return pdFAIL. */
BaseType_t GSM_SIM7022_QueueDial(const char *number, uint32_t tag);
BaseType_t GSM_SIM7022_QueueHangup(uint32_t tag);
/* Legacy API name: activates packet data on the selected radio technology. */
BaseType_t GSM_SIM7022_QueueGprsStart(const char *apn, const char *user,
                                  const char *password, uint32_t tag);
BaseType_t GSM_SIM7022_QueueGprsOpen(const char *host, uint16_t port, uint32_t tag);
BaseType_t GSM_SIM7022_QueueGprsSend(const uint8_t *data, size_t length, uint32_t tag);
BaseType_t GSM_SIM7022_QueueGprsStop(uint32_t tag);

/* Callbacks execute in the GSM task. Copy strings before returning.
 * A +CMT header/body is delivered separately from AT command responses.
 * Authentication of SMS commands and alarm routing belong to the caller.
 */
void GSM_SIM7022_OnLine(const char *line);
void GSM_SIM7022_OnSms(const char *header, const char *body);
void GSM_SIM7022_OnResult(uint32_t tag, int result);

#ifdef __cplusplus
}
#endif

#endif
