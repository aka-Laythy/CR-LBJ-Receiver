#ifndef __GPS_H
#define __GPS_H

#include "debug.h"
#include <stdbool.h>
#include <stdint.h>

/*=============================================================================
 * GPS 模块驱动（DX-GP21 GNSS 定位模组）
 * 接口：USART1
 * 引脚：PD5(TX)、PD6(RX)
 * 波特率：115200 bps（模组默认值），8N1，无流控
 * 通信方式：RX 中断 → gps_line_buf 组帧，TX 未使用（无需向 GPS 发命令）
 * 数据格式：NMEA-0183 协议，由 GNRMC/GNGGA 解析
 *===========================================================================*/

/*=============================================================================
 * GPS 解析数据结构体
 *===========================================================================*/
typedef struct {
    int32_t     latitude;      // 纬度 * 1e6（39.123456 → 39123456）
    char        lat_dir;       // 'N' 或 'S'
    int32_t     longitude;     // 经度 * 1e6（116.654321 → 116654321）
    char        lon_dir;       // 'E' 或 'W'
    uint16_t    year;          // 年（如 2026）
    uint8_t     month;         // 月（1-12）
    uint8_t     day;           // 日（1-31）
    uint8_t     hour;          // 时（北京时间 0-23）
    uint8_t     minute;        // 分（0-59）
    uint8_t     second;        // 秒（0-59）
    uint32_t    timestamp;     // UTC 时间戳（秒）
    bool        valid;         // 定位是否有效
} GPS_Data_TypeDef;

/*=============================================================================
 * 函数声明
 *===========================================================================*/
void     GPS_Init(void);
void     GPS_ParseNMEA(void);
bool     GPS_GetLatestData(GPS_Data_TypeDef *data);
void     GPS_ClearData(void);

#endif /* __GPS_H */
