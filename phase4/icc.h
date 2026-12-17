#pragma once
#include <stdint.h>
int icc_init(void);
int icc_send(uint8_t major, uint16_t minor, const uint8_t *data, uint16_t len);
void icc_power(int restart);
void icc_led(uint8_t blue, uint8_t white, uint8_t orange);
