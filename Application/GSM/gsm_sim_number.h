#ifndef GSM_SIM_NUMBER_H
#define GSM_SIM_NUMBER_H

/* One selected modem publishes the first valid +CNUM record. */
#define GSM_SIM_NUMBER_CAPACITY 17U
void GSM_SimNumberClear(void);
void GSM_SimNumberCapture(const char *line);
void GSM_SimNumberRead(char out[GSM_SIM_NUMBER_CAPACITY]);

#endif
