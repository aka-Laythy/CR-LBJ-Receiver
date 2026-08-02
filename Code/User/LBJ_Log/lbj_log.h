#ifndef __LBJ_LOG_H
#define __LBJ_LOG_H

#include <stdint.h>
#include <stdbool.h>
#include "LBJ/lbj.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ================================================================
 *  LBJ 消息 Flash 日志模块
 *
 *  存储格式: W25Q64_分区规划.md + LBJ_Flash_Format.md
 *  每页 256B = 2 条记录 (114B × 2)，末尾 28B 填 0xFF
 * ================================================================ */

/* 目录 Magic */
#define LBJ_LOG_MAGIC       0x4C424A01UL  /* "LBJ" + v1 */

/* 单条记录 Magic */
#define LBJ_RECORD_MAGIC    0xABCD

/* CRC-16 Modbus polynomial */
#define CRC16_POLY          0x8005

/* ================================================================
 *  单条 Flash 记录结构 (114 字节)
 *  与 LBJ_Flash_Format.md 严格对齐
 * ================================================================ */
typedef struct __attribute__((packed)) {
    /* UTC 时间戳 (8B) */
    uint32_t utc_sec;          /* 0x00: UTC 秒数，无效填 0xFFFFFFFF */
    uint32_t utc_usec;         /* 0x04: UTC 微秒，无效填 0xFFFFFFFF */

    /* 基本帧 (16B) */
    uint8_t  has_basic;        /* 0x08: 1=有，0xFF=无 */
    uint8_t  train_id[8];       /* 0x09: 车次号，右补 0x00，无效全 0xFF */
    int16_t  speed;             /* 0x11: km/h，无效填 0xFFFF */
    uint8_t  km_post[4];       /* 0x13: 公里标，不足4位右补 0x00，无效全 0xFF */
    uint8_t  direction;        /* 0x17: 1=下行/奇, 3=上行/偶，无效填 0xFF */

    /* 扩展帧 (44B) */
    uint8_t  has_extended;      /* 0x18: 1=有，0xFF=无 */
    uint8_t  prefix[4];        /* 0x19: 机车前缀，右补 0x00，无效全 0xFF */
    uint16_t loco_type_code;    /* 0x1D: 机型代码，无效填 0xFFFF */
    uint8_t  loco_model[16];    /* 0x1F: 机车型号，右补 0x00 */
    uint8_t  loco_number[8];   /* 0x2F: 机车编号，右补 0x00 */
    uint16_t route_len;         /* 0x37: 线路名 GBK 字节数，无效填 0xFFFF */
    uint8_t  route_gbk[32];    /* 0x39: 线路名 GBK，右补 0x00 */

    /* GPS 数据 (12B) */
    int32_t  latitude;          /* 0x59: 纬度×1e6，无效填 0x80000000 */
    int32_t  longitude;         /* 0x5D: 经度×1e6，无效填 0x80000000 */
    uint8_t  lat_dir;          /* 0x61: 'N'/'S'，无效填 0xFF */
    uint8_t  lon_dir;          /* 0x62: 'E'/'W'，无效填 0xFF */
    uint16_t gps_valid;        /* 0x63: 0=无效, 1=GPS, 2=DGPS，无效填 0xFFFF */

    /* 元数据 (8B) */
    int16_t  rssi_dbm;         /* 0x65: RSSI dBm，无效填 0x7FFF */
    uint32_t ric;              /* 0x67: POCSAG RIC，无效填 0xFFFFFFFF */

    /* 校验 (4B) */
    uint16_t crc16;            /* 0x6B: CRC-16(Modbus)，覆盖 0x00~0x6C */
    uint16_t seq;              /* 0x6D: 序列号，递增 */

    /* 页内保留 (3B) */
    uint8_t  reserved[3];      /* 0x6F: 填 0xFF */
} LBJ_Log_Record_t;

_Static_assert(sizeof(LBJ_Log_Record_t) == 114,
    "LBJ_Log_Record_t should be 114 bytes (111 data + 3 reserved)");

/* 记录有效数据大小（不含 reserved，CRC 只计算到这里） */
#define LBJ_LOG_REC_DATA_SIZE  111

/* ================================================================
 *  目录结构 (256 字节，仅前 8 字节有效)
 * ================================================================ */
typedef struct __attribute__((packed)) {
    uint32_t magic;            /* 0x00: 0x4C424A01，无效填 0xFFFFFFFF */
    uint32_t count;            /* 0x04: 已写入记录总数，无效填 0xFFFFFFFF */
} LBJ_Log_Dir_t;

/* ================================================================
 *  GPS UTC 时间戳转换
 * ================================================================ */

/* 是否为 UTC 秒无效值 */
#define LBJ_LOG_UTC_INVALID(sec)  ((sec) == 0xFFFFFFFFUL)

/* 从 GPS_Data_TypeDef (year/month/day/hour/minute/second) 计算 UTC 秒数 */
uint32_t GPS_to_UTC_Sec(uint16_t year, uint8_t month, uint8_t day,
                       uint8_t hour, uint8_t minute, uint8_t second);

/* ================================================================
 *  CRC-16 Modbus 计算
 * ================================================================ */
uint16_t CRC16_Compute(const uint8_t *data, uint16_t len);

/* ================================================================
 *  初始化 (上电调用一次)
 *  读目录页，判断是否首次使用
 * ================================================================ */
void LBJ_Log_Init(void);

/* ================================================================
 *  写入单条记录
 *  自动组装字段、计算 CRC、写入 Flash、更新目录
 *  消息存入 Flash 后返回 (非阻塞，无缓冲)
 * ================================================================ */
void LBJ_Log_Write(const LBJ_Message_t *msg, int16_t rssi,
                   int32_t lat, int32_t lon,
                   uint8_t lat_dir, uint8_t lon_dir, uint8_t gps_valid,
                   uint32_t utc_sec, uint32_t utc_usec);

/* ================================================================
 *  按索引读取原始记录字节
 * ================================================================ */
bool LBJ_Log_Read(uint32_t index, uint8_t *rec);

/* ================================================================
 *  查询当前已写入记录总数
 * ================================================================ */
uint32_t LBJ_Log_GetCount(void);

/* ================================================================
 *  擦除整个 LBJ 分区 (供上位机回收)
 *  会完整擦除 0x504000 ~ 0x7FFFFF (需较长时序)
 * ================================================================ */
void LBJ_Log_EraseAll(void);

#ifdef __cplusplus
}
#endif

#endif /* __LBJ_LOG_H */
