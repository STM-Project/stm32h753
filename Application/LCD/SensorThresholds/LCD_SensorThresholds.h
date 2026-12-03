#ifndef LCD_SENSOR_THRESHOLDS_H
#define LCD_SENSOR_THRESHOLDS_H
#include <stdint.h>
#define LCD_THRESHOLD_PORTS 20
#define LCD_THRESH_BACK 2 /* Return to the parent /set panel (not a save). */
#include "http_sensor_settings.h"
/* Same type and units as the shared HTTP/SD model. */
typedef HttpSensorSettings LCD_SensorThreshold;
enum
{
	LCD_THRESH_UPDATE = 0,
	LCD_THRESH_ENTER = 1,
	LCD_THRESH_EXIT = 2
};
/* Snapshot of committed shared settings. NULL until WiFi loads the model. */
const LCD_SensorThreshold *LCD_SensorThresholdGet ( unsigned port, unsigned humidity );
extern unsigned lcdThresholdPort; /* 1..20, default 1 */
extern unsigned lcdThresholdHumidity; /* 0: temperature only; 1: temperature + RH. */
extern volatile int lcdThresholdResult;
/* The /set screen submits staged thresholds to the shared settings owner. */
int LCD_ThresholdDraftPending ( unsigned port );
int LCD_ThresholdDraftSubmit ( unsigned port );
void LCD_ThresholdDraftSaved ( unsigned port );
/* Returns LCD_THRESH_BACK or 0; -1 mode, -2 LCD resolution,
 * -3 SD font, -4 touch registration. Font files: Arial 12, 14, 18 bold.
 */
int LCD_SensorThresholds ( uint8_t mode );
/* Strict parser shared by editing and host tests; field 0=name, 1..7 numeric.
 * Accepts comma or dot for decimals. Does not change sensor on failure.
 * Delay editor accepts integer seconds (displayed as mm:ss on the card).
 */
int LCD_SensorThresholdSetField ( LCD_SensorThreshold *sensor, unsigned humidity,
								  unsigned field, const char *text );
#endif
