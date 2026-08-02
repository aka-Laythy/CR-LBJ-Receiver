#ifndef __MAIN_H
#define __MAIN_H

#include <stdint.h>
#include <stdbool.h>

#define RSSI_SIGNAL_THRESHOLD_DEFAULT  (-80)

extern int16_t  g_rssi_threshold;
extern volatile bool g_cfg_bit_flip;
extern volatile bool g_cfg_msb_comp;
extern volatile bool g_cfg_byte_ivrt;

void RSSI_Threshold_Save(int16_t val);

#endif
