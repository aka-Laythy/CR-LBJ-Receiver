#include "lbj_log.h"
#include "LBJ/lbj.h"
#include "SPI_Flash/spi_flash.h"
#include <string.h>

/* ================================================================
 *  内部状态
 * ================================================================ */
static uint32_t g_count = 0;
static uint32_t g_seq = 0;

static void _write_dir_magic(void)
{
    uint8_t dir[4];
    dir[0] = 0x4C;
    dir[1] = 0x42;
    dir[2] = 0x4A;
    dir[3] = 0x01;
    SPI_Flash_PageProgram(FLASH_PART_LBJ_ADDR, dir, sizeof(dir));
}

static uint8_t _record_seq_empty(const uint8_t *page, uint16_t off)
{
    return (page[off + 0x6D] == 0xFF && page[off + 0x6E] == 0xFF);
}

static uint32_t _scan_record_count(void)
{
    uint8_t page[SPI_FLASH_PAGE_SIZE];
    uint32_t count = 0;

    for (uint32_t i = 0; i < LBJ_LOG_PAGE_COUNT; i++) {
        uint32_t addr = FLASH_PART_LBJ_ADDR + LBJ_LOG_RECORDS_OFFSET
                      + i * SPI_FLASH_PAGE_SIZE;
        SPI_Flash_ReadData(addr, page, SPI_FLASH_PAGE_SIZE);

        if (_record_seq_empty(page, 0)) {
            return count;
        }
        count++;

        if (_record_seq_empty(page, LBJ_LOG_RECORD_SIZE)) {
            return count;
        }
        count++;
    }

    return count;
}

/* ================================================================
 *  CRC-16 Modbus (polynomial 0x8005)
 * ================================================================ */
uint16_t CRC16_Compute(const uint8_t *data, uint16_t len)
{
    uint16_t crc = 0xFFFF;
    for (uint16_t i = 0; i < len; i++) {
        crc ^= (uint16_t)data[i];
        for (uint8_t j = 0; j < 8; j++) {
            if (crc & 0x0001) {
                crc = (crc >> 1) ^ 0xA001;
            } else {
                crc >>= 1;
            }
        }
    }
    return crc;
}

/* ================================================================
 *  UTC 秒数计算 (从 GPS_Data_TypeDef 字段计算)
 * ================================================================ */
static uint8_t _days_in_month(uint16_t year, uint8_t month)
{
    static const uint8_t dim[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    if (month == 2) {
        if ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0))
            return 29;
    }
    return dim[month - 1];
}

uint32_t GPS_to_UTC_Sec(uint16_t year, uint8_t month, uint8_t day,
                       uint8_t hour, uint8_t minute, uint8_t second)
{
    if (year < 2000 || month < 1 || month > 12 || day < 1)
        return 0xFFFFFFFFUL;

    uint32_t secs = 0;
    for (uint16_t y = 1970; y < year; y++) {
        secs += 365 + (((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) ? 1 : 0);
    }
    for (uint8_t m = 1; m < month; m++)
        secs += _days_in_month(year, m);
    secs += (uint32_t)(day - 1);
    secs *= 86400UL;
    secs += (uint32_t)hour * 3600UL + (uint32_t)minute * 60UL + second;
    return secs;
}

/* ================================================================
 *  内部: 填充字符串字段
 *  dst: 目标缓冲区
 *  dlen: 目标最大长度
 *  src: 源字符串 (可 NULL)
 * ================================================================ */
static void _fill_str(uint8_t *dst, uint8_t dlen, const char *src)
{
    if (src == NULL || src[0] == '\0') {
        memset(dst, 0xFF, dlen);
        return;
    }
    uint8_t si = 0;
    while (si < dlen && src[si] != '\0') {
        dst[si] = (uint8_t)src[si];
        si++;
    }
    if (si < dlen)
        memset(dst + si, 0x00, dlen - si);
}

/* ================================================================
 *  内部: 取字符串有效长度
 * ================================================================ */
static uint8_t _strlen(const char *s, uint8_t max)
{
    uint8_t n = 0;
    while (n < max && s[n] != '\0') n++;
    return n;
}

/* ================================================================
 *  内部: 将车次号写入 8 字节字段
 * ================================================================ */
static void _pack_train_id(uint8_t *dst, const char *train_id)
{
    if (train_id == NULL || train_id[0] == '\0') {
        memset(dst, 0xFF, 8);
        return;
    }
    uint8_t len = _strlen(train_id, 8);
    memcpy(dst, train_id, len);
    if (len < 8)
        memset(dst + len, 0x00, 8 - len);
}

/* ================================================================
 *  内部: 将公里标打包 (最多 4 字节 BCD 数字)
 *  输入如 "0529" → 输出 4 字节
 * ================================================================ */
static void _pack_km_post(uint8_t *dst, const char *km_post, uint8_t klen)
{
    if (km_post == NULL || klen == 0) {
        memset(dst, 0xFF, 4);
        return;
    }
    if (klen > 4) klen = 4;
    memcpy(dst, km_post, klen);
    if (klen < 4)
        memset(dst + klen, 0x00, 4 - klen);
}

/* ================================================================
 *  内部: 打包单条记录到字节缓冲区
 *  rec: 输出缓冲区 (至少 LBJ_LOG_RECORD_SIZE 字节)
 * ================================================================ */
static void _pack_record(uint8_t *rec, const LBJ_Message_t *msg,
                         int16_t rssi,
                         int32_t lat, int32_t lon,
                         uint8_t lat_dir, uint8_t lon_dir, uint8_t gps_valid,
                         uint32_t utc_sec, uint32_t utc_usec)
{
    memset(rec, 0xFF, LBJ_LOG_RECORD_SIZE);

    /* 0x00-0x07: UTC 时间戳 */
    rec[0x00] = (uint8_t)(utc_sec);
    rec[0x01] = (uint8_t)(utc_sec >> 8);
    rec[0x02] = (uint8_t)(utc_sec >> 16);
    rec[0x03] = (uint8_t)(utc_sec >> 24);
    rec[0x04] = (uint8_t)(utc_usec);
    rec[0x05] = (uint8_t)(utc_usec >> 8);
    rec[0x06] = (uint8_t)(utc_usec >> 16);
    rec[0x07] = (uint8_t)(utc_usec >> 24);

    /* 0x08: has_basic */
    rec[0x08] = msg->has_train_id ? 1 : 0xFF;

    /* 0x09-0x10: train_id[8] */
    _pack_train_id(rec + 0x09, msg->train_id);

    /* 0x11-0x12: speed */
    if (msg->has_speed) {
        rec[0x11] = (uint8_t)(msg->speed);
        rec[0x12] = (uint8_t)((uint16_t)msg->speed >> 8);
    } else {
        rec[0x11] = 0xFF;
        rec[0x12] = 0xFF;
    }

    /* 0x13-0x16: km_post[4] */
    if (msg->has_km) {
        uint8_t klen = _strlen(msg->km_post, 8);
        _pack_km_post(rec + 0x13, msg->km_post, klen);
    } else {
        memset(rec + 0x13, 0xFF, 4);
    }

    /* 0x17: direction */
    if (msg->has_train_id) {
        rec[0x17] = msg->train_odd_even ? 3 : 1;
    } else {
        rec[0x17] = 0xFF;
    }

    /* 0x18: has_extended */
    rec[0x18] = msg->is_extended ? 1 : 0xFF;

    /* 0x19-0x58: 扩展帧字段 (64 字节) */
    if (msg->is_extended) {
        _fill_str(rec + 0x19, 4, msg->prefix);
        rec[0x1D] = (uint8_t)(msg->loco_type_code);
        rec[0x1E] = (uint8_t)(msg->loco_type_code >> 8);
        _fill_str(rec + 0x1F, 16, msg->loco_model);
        _fill_str(rec + 0x2F,  8, msg->loco_number);
        rec[0x37] = (uint8_t)(msg->route_gbk_len);
        rec[0x38] = (uint8_t)(msg->route_gbk_len >> 8);
        uint8_t rl = msg->route_gbk_len;
        if (rl > 32) rl = 32;
        memcpy(rec + 0x39, msg->route_gbk, rl);
    } else {
        memset(rec + 0x19, 0xFF, 4);
        rec[0x1D] = 0xFF; rec[0x1E] = 0xFF;
        memset(rec + 0x1F, 0xFF, 16);
        memset(rec + 0x2F, 0xFF, 8);
        rec[0x37] = 0xFF; rec[0x38] = 0xFF;
        memset(rec + 0x39, 0xFF, 32);
    }

    /* 0x59-0x64: GPS 数据 (12 字节)
     * int32_t 直接强转 uint8_t 会因符号扩展破坏数据，必须先用 uint32_t 桥接 */
    uint32_t ulat = (uint32_t)lat;
    uint32_t ulon = (uint32_t)lon;
    rec[0x59] = (uint8_t)(ulat);
    rec[0x5A] = (uint8_t)(ulat >> 8);
    rec[0x5B] = (uint8_t)(ulat >> 16);
    rec[0x5C] = (uint8_t)(ulat >> 24);
    rec[0x5D] = (uint8_t)(ulon);
    rec[0x5E] = (uint8_t)(ulon >> 8);
    rec[0x5F] = (uint8_t)(ulon >> 16);
    rec[0x60] = (uint8_t)(ulon >> 24);
    rec[0x61] = lat_dir;
    rec[0x62] = lon_dir;
    rec[0x63] = (uint8_t)gps_valid;
    rec[0x64] = (uint8_t)(gps_valid >> 8);

    /* 0x65-0x6A: 元数据 (6 字节) */
    if (rssi == 0x7FFF) {
        rec[0x65] = 0xFF;
        rec[0x66] = 0x7F;
    } else {
        rec[0x65] = (uint8_t)(rssi);
        rec[0x66] = (uint8_t)((uint16_t)rssi >> 8);
    }
    rec[0x67] = (uint8_t)(msg->ric);
    rec[0x68] = (uint8_t)(msg->ric >> 8);
    rec[0x69] = (uint8_t)(msg->ric >> 16);
    rec[0x6A] = (uint8_t)(msg->ric >> 24);

    /* 0x6B-0x6C: CRC-16 (覆盖 0x00~0x6A = 107 字节，不含 CRC 字段自身) */
    uint16_t crc = CRC16_Compute(rec, 0x6B);
    rec[0x6B] = (uint8_t)(crc);
    rec[0x6C] = (uint8_t)(crc >> 8);

    /* 0x6D-0x6E: 序列号 */
    rec[0x6D] = (uint8_t)(g_seq);
    rec[0x6E] = (uint8_t)(g_seq >> 8);

    /* 0x6F-0x71: reserved 填 0xFF */
    rec[0x6F] = 0xFF;
    rec[0x70] = 0xFF;
    rec[0x71] = 0xFF;
}

/* ================================================================
 *  初始化
 * ================================================================ */
void LBJ_Log_Init(void)
{
    uint8_t dir[8];
    SPI_Flash_ReadData(FLASH_PART_LBJ_ADDR, dir, 8);

    if (dir[0] != 0x4C || dir[1] != 0x42
        || dir[2] != 0x4A || dir[3] != 0x01) {
        SPI_Flash_SectorErase(FLASH_PART_LBJ_ADDR);
        _write_dir_magic();
    }

    g_count = _scan_record_count();
    if (g_count > LBJ_LOG_MAX_RECORDS) g_count = LBJ_LOG_MAX_RECORDS;
    g_seq = g_count;
}

/* ================================================================
 *  写入单条记录
 * ================================================================ */
void LBJ_Log_Write(const LBJ_Message_t *msg, int16_t rssi,
                   int32_t lat, int32_t lon,
                   uint8_t lat_dir, uint8_t lon_dir, uint8_t gps_valid,
                   uint32_t utc_sec, uint32_t utc_usec)
{
    uint8_t rec[LBJ_LOG_RECORD_SIZE];
    _pack_record(rec, msg, rssi, lat, lon,
                  lat_dir, lon_dir, gps_valid, utc_sec, utc_usec);

    uint32_t page_num = g_count / 2;
    uint32_t slot     = g_count % 2;
    uint32_t addr     = FLASH_PART_LBJ_ADDR + LBJ_LOG_RECORDS_OFFSET
                       + page_num * SPI_FLASH_PAGE_SIZE
                       + slot * LBJ_LOG_RECORD_SIZE;

    SPI_Flash_PageProgram(addr, rec, LBJ_LOG_RECORD_SIZE);

    g_count++;
    g_seq++;
}

/* ================================================================
 *  按索引读取原始记录字节
 * ================================================================ */
bool LBJ_Log_Read(uint32_t index, uint8_t *rec)
{
    if (index >= g_count) return false;
    uint32_t page_num = index / 2;
    uint32_t slot     = index % 2;
    uint32_t addr     = FLASH_PART_LBJ_ADDR + LBJ_LOG_RECORDS_OFFSET
                       + page_num * SPI_FLASH_PAGE_SIZE
                       + slot * LBJ_LOG_RECORD_SIZE;
    SPI_Flash_ReadData(addr, rec, LBJ_LOG_RECORD_SIZE);
    return true;
}

/* ================================================================
 *  查询记录总数
 * ================================================================ */
uint32_t LBJ_Log_GetCount(void)
{
    return g_count;
}

/* ================================================================
 *  擦除整个 LBJ 分区
 * ================================================================ */
void LBJ_Log_EraseAll(void)
{
    uint32_t addr = FLASH_PART_LBJ_ADDR;
    while (addr < FLASH_PART_LBJ_ADDR + FLASH_PART_LBJ_SIZE) {
        SPI_Flash_SectorErase(addr);
        addr += SPI_FLASH_SECTOR_SIZE;
    }
    g_count = 0;
    g_seq = 0;
}
