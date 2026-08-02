#include "debug.h"
#include "main.h"
#include "Tick.h"
#include "schedule.h"
#include "Key.h"
#include "BLE.h"
#include "GPS.h"
#include "OLED/Menu.h"
#include "SPI_Bus/spi_bus.h"
#include "SX1276/sx1276.h"
#include "SPI_Flash/spi_flash.h"
#include "FlashBurn/flash_burn.h"
#include "bit_capture.h"
#include "POCSAG/pocsag.h"
#include "LBJ/lbj.h"
#include "LBJ_Log/lbj_log.h"
#include "str_util.h"
#include <string.h>

/* 串口调试输出宏 — 使用 BLE/USART2（PD2 TX, 921600） */
#define DBG(msg)    BLE_SendString((const uint8_t *)(msg))
#define DBGx(msg)   do { DBG(msg); Tick_DelayMs(10); } while(0)

/* RSSI 阈值 (用于 AFC 重启边沿检测, 可在菜单中调节) */
int16_t g_rssi_threshold = RSSI_SIGNAL_THRESHOLD_DEFAULT;

/* 射频解码补偿标志 (可在射频调试页切换) */
volatile bool g_cfg_bit_flip  = false;
volatile bool g_cfg_msb_comp  = false;
volatile bool g_cfg_byte_ivrt = false;

static void BLE_SendDataBlocking(const uint8_t *data, uint16_t len)
{
    uint16_t i = 0;
    while (i < len) {
        if (BLE_SendByte(data[i])) {
            i++;
        } else {
            Tick_DelayMs(1);
        }
    }
}

/* ================================================================
 *  全局运行统计
 * ================================================================ */
static volatile uint32_t g_lbj_rx_count = 0;
static volatile int16_t  g_last_rssi = -128;
static volatile uint32_t g_heartbeat_ms = 0;
static volatile uint32_t g_last_irq_count = 0;

/* ================================================================
 *  GPS 实时数据（LBJ_Log 写入时使用）
 * ================================================================ */
static GPS_Data_TypeDef g_gps_latest = {0};

/* ================================================================
 *  POCSAG 解码回调
 *  收到完整 POCSAG 消息后触发
 * ================================================================ */
static void on_pocsag_message(uint32_t ric, uint8_t function,
                               const char *text, uint8_t len,
                               int16_t rssi)
{
    (void)rssi;

    /* 送入 LBJ 解析层 */
    LBJ_ParsePOCSAG(ric, function, text, len, g_last_rssi);
}

/* ================================================================
 *  LBJ 解析回调
 *  收到完整 LBJ 消息后触发，通过蓝牙输出并存入 Flash
 * ================================================================ */
static void on_lbj_message(const LBJ_Message_t *msg)
{
    g_lbj_rx_count++;

    /* 存入 Flash 日志 */
    LBJ_Log_Write(msg,
                  msg->rssi_dbm,
                  g_gps_latest.latitude,
                  g_gps_latest.longitude,
                  (uint8_t)g_gps_latest.lat_dir,
                  (uint8_t)g_gps_latest.lon_dir,
                  g_gps_latest.valid ? 1 : 0,
                  g_gps_latest.timestamp,
                  0xFFFFFFFF);

    /* 蓝牙输出（同原逻辑） */
    char out[384];
    int n = 0;

    memcpy(out + n, "[LBJ] RIC=", 10); n += 10;
    n += utox32(out + n, msg->ric, 6);
    memcpy(out + n, " Fn=", 4); n += 4;
    n += utoa16(out + n, msg->function);
    memcpy(out + n, " RSSI=", 6); n += 6;
    n += itoa16(out + n, msg->rssi_dbm);
    memcpy(out + n, "\r\n", 2); n += 2;

    if (msg->has_train_id) {
        memcpy(out + n, "  Train=", 8); n += 8;
        /* 车次前缀 (Z/T/K/G/C/D 等, 来自扩展帧) */
        {
            uint8_t plen = 0;
            while (msg->prefix[plen]) plen++;
            if (plen > 2) plen = 2;
            if (plen) { memcpy(out + n, msg->prefix, plen); n += plen; }
        }
        uint8_t tlen = 0;
        while (msg->train_id[tlen]) tlen++;
        memcpy(out + n, msg->train_id, tlen); n += tlen;
        memcpy(out + n, " (", 2); n += 2;
        memcpy(out + n, msg->train_odd_even ? "even" : "odd", msg->train_odd_even ? 4 : 3);
        n += msg->train_odd_even ? 4 : 3;
        memcpy(out + n, ")\r\n", 3); n += 3;
    }
    if (msg->has_speed) {
        memcpy(out + n, "  Speed=", 8); n += 8;
        n += itoa16(out + n, msg->speed);
        memcpy(out + n, " km/h\r\n", 7); n += 7;
    }
    if (msg->has_km) {
        memcpy(out + n, "  KM=", 5); n += 5;
        uint8_t klen = 0;
        while (msg->km_post[klen]) klen++;
        if (klen >= 5) {
            memcpy(out + n, msg->km_post, 4); n += 4;
            out[n++] = '.';
            out[n++] = msg->km_post[4];
        } else if (klen >= 2) {
            memcpy(out + n, msg->km_post, klen - 1); n += klen - 1;
            out[n++] = '.';
            out[n++] = msg->km_post[klen - 1];
        } else if (klen == 1) {
            out[n++] = '0';
            out[n++] = '.';
            out[n++] = msg->km_post[0];
        } else {
            memcpy(out + n, "---.-", 5); n += 5;
        }
        memcpy(out + n, "\r\n", 2); n += 2;
    }

    if (msg->is_extended && msg->loco_model[0]) {
        memcpy(out + n, "  Loco=", 7); n += 7;
        uint8_t ml = 0;
        while (msg->loco_model[ml]) ml++;
        memcpy(out + n, msg->loco_model, ml); n += ml;
        if (msg->loco_number[0]) {
            out[n++] = '-';
            uint8_t nl = 0;
            while (msg->loco_number[nl]) nl++;
            memcpy(out + n, msg->loco_number, nl); n += nl;
        }
        memcpy(out + n, "\r\n", 2); n += 2;
    }

    if (msg->is_extended && msg->route_gbk_len > 0) {
        memcpy(out + n, "  Route=", 8); n += 8;
        memcpy(out + n, msg->route_gbk, msg->route_gbk_len); n += msg->route_gbk_len;
        memcpy(out + n, "\r\n", 2); n += 2;
    }

    memcpy(out + n, "  Raw=", 6); n += 6;
    {
        uint8_t rlen = msg->raw_len;
        if (rlen > 255) rlen = 255;
        if (n + rlen + 4 >= (int)sizeof(out)) rlen = (uint8_t)(sizeof(out) - n - 4);
        memcpy(out + n, msg->raw_text, rlen); n += rlen;
    }
    memcpy(out + n, "\r\n", 2); n += 2;

    BLE_SendDataBlocking((const uint8_t *)out, (uint16_t)n);
}

/* ================================================================
 *  调度任务 0: GPS NMEA 解析
 * ================================================================ */
void schedule_task0(void)
{
    GPS_ParseNMEA();
    GPS_Data_TypeDef gps;
    if (GPS_GetLatestData(&gps)) {
        g_gps_latest = gps;
    }
}

/* ================================================================
 *  调度任务 1: SX1276 射频接收处理
 *  ISR (bit_capture_isr) 在 DCLK 上升沿采集 bit 并组装 byte。
 *  本任务从 bit 缓冲区取字节送入 POCSAG 解码器。
 * ================================================================ */

void schedule_task1(void)
{
    int16_t rssi;
    uint32_t irqs;
    char hb[96];
    int n;
    static int16_t prev_rssi = -128;
    static uint8_t rssi_first = 1;

    /* 读取 RSSI */
    rssi = SX1276_ReadRSSI();
    g_last_rssi = rssi;

    /* 首次运行: 用当前 RSSI 初始化 prev_rssi, 避免 -128 导致的误触发 */
    if (rssi_first) {
        rssi_first = 0;
        prev_rssi = rssi;
    }

    /* RSSI 跳变检测: 信号出现 → 重启接收器让 AFC 重新锁定真信号 */
    if (prev_rssi < g_rssi_threshold && rssi >= g_rssi_threshold) {
        SX1276_ReEnterRx();
    }
    prev_rssi = rssi;

    /* 从 bit_capture 取出组装好的字节, 送入 POCSAG */
    while (bit_capture_available() > 0) {
        POCSAG_FeedByte(bit_capture_get_byte());
    }

    POCSAG_Process();

    /* RSSI + EXTI 心跳: 每 5 秒输出一次 */
    if ((uint32_t)(tick_ms - g_heartbeat_ms) >= 5000) {
        g_heartbeat_ms = tick_ms;
        irqs = bit_capture_irq_count();
        n = 0;
        memcpy(hb + n, "[HB] RSSI=", 10); n += 10;
        n += itoa16(hb + n, rssi);
        memcpy(hb + n, " EXT=", 5); n += 5;
        n += utoa16(hb + n, (uint16_t)((irqs - g_last_irq_count) / 5));
        memcpy(hb + n, "Hz Ov=", 6); n += 6;
        n += utoa16(hb + n, bit_capture_overflow());
        memcpy(hb + n, " Sy=", 4); n += 4;
        n += utoa16(hb + n, (uint16_t)POCSAG_GetSyncHits());
        memcpy(hb + n, " B+=", 4); n += 4;
        n += utoa16(hb + n, (uint16_t)POCSAG_GetBchPass());
        memcpy(hb + n, " B-=", 4); n += 4;
        n += utoa16(hb + n, (uint16_t)POCSAG_GetBchFail());
        memcpy(hb + n, " Msg=", 5); n += 5;
        n += utoa16(hb + n, (uint16_t)g_lbj_rx_count);
        memcpy(hb + n, " Rx=", 4); n += 4;
        {
            static const char hex[] = "0123456789ABCDEF";
            uint8_t raw[4];
            POCSAG_GetRawSample(raw, 4);
            for (uint8_t i = 0; i < 4; i++) {
                hb[n++] = hex[raw[i] >> 4];
                hb[n++] = hex[raw[i] & 0xF];
            }
        }
        memcpy(hb + n, "\r\n", 2); n += 2;
        BLE_SendData((const uint8_t *)hb, (uint16_t)n);
        g_last_irq_count = irqs;
    }
}

/* ================================================================
 *  RSSI 阈值 Flash 存储
 *  格式: Magic "RSTH"(4B) + Version(1B) + Value(1B,int8_t) + Checksum(1B)
 *  地址 0x001000 (配置分区第二扇区, 不与 BW config 冲突)
 * ================================================================ */
static void rssi_threshold_load(void)
{
    uint8_t buf[11];
    SPI_Flash_ReadData(FLASH_PART_THRESHOLD_ADDR, buf, 11);
    uint32_t magic = ((uint32_t)buf[0]<<24)|((uint32_t)buf[1]<<16)
                   | ((uint32_t)buf[2]<<8) | buf[3];
    if (magic != THRESHOLD_CONFIG_MAGIC) return;
    uint8_t ver = buf[4];
    uint8_t ck_len = 6;              /* v1: checksum at [6] */
    if (ver >= 3) ck_len = 10;       /* v3: checksum at [10] (CapFalling 实验残留) */
    else if (ver >= 2) ck_len = 9;   /* v2: checksum at [9] */
    uint8_t ck = 0;
    for (uint8_t i = 0; i < ck_len; i++) ck ^= buf[i];
    if (ck != buf[ck_len]) return;
    int16_t v = -(int16_t)(int8_t)buf[5];
    if (v < -120) v = -120;
    if (v > -50)  v = -50;
    g_rssi_threshold = v;
    if (ver >= 2) {
        g_cfg_bit_flip  = buf[6] ? true : false;
        g_cfg_msb_comp  = buf[7] ? true : false;
        g_cfg_byte_ivrt = buf[8] ? true : false;
    }
}

void RSSI_Threshold_Save(int16_t val)
{
    if (val > -50) val = -50;
    if (val < -120) val = -120;

    uint8_t buf[10];
    buf[0] = (uint8_t)(THRESHOLD_CONFIG_MAGIC >> 24);
    buf[1] = (uint8_t)(THRESHOLD_CONFIG_MAGIC >> 16);
    buf[2] = (uint8_t)(THRESHOLD_CONFIG_MAGIC >> 8);
    buf[3] = (uint8_t)(THRESHOLD_CONFIG_MAGIC);
    buf[4] = 2;
    buf[5] = (uint8_t)(int8_t)(-val);
    buf[6] = g_cfg_bit_flip  ? 1 : 0;
    buf[7] = g_cfg_msb_comp  ? 1 : 0;
    buf[8] = g_cfg_byte_ivrt ? 1 : 0;
    uint8_t ck = 0;
    for (uint8_t i = 0; i < 9; i++) ck ^= buf[i];
    buf[9] = ck;
    uint32_t sector_start = FLASH_PART_THRESHOLD_ADDR & ~(SPI_FLASH_SECTOR_SIZE - 1);
    SPI_Flash_SectorErase(sector_start);
    SPI_Flash_PageProgram(FLASH_PART_THRESHOLD_ADDR, buf, 10);
    g_rssi_threshold = val;
}

int8_t essentials(void)
{
    NVIC_PriorityGroupConfig(NVIC_PriorityGroup_1);
    SystemCoreClockUpdate();
    __enable_irq();
    Tick_Init();            // SysTick 1ms 全局嘀嗒时钟
    return 1;
}

/* ================================================================
 *  主函数
 * ================================================================ */
int main(void)
{
    /* 冷启动等待内部 LDO / HSI 稳定 (SysTick 尚未就绪, 用空转) */
    for (volatile uint32_t _i = 0; _i < 1000000; _i++) {
        __NOP();
    }

    while(!essentials());
    Tick_DelayMs(300);      /* 外设供电稳定 */

    /* ---- 初始化 BLE/USART2 PD2 TX (115200 → AT改波特率 → 921600) ---- */
    BLE_Init();

    GPS_Init();

    SPI_Bus_Init();
    SPI_Flash_Init();
    /* 注释保留 (省 Flash): 启动 Flash 打印
    if (SPI_Flash_Init())
        DBG("[BOOT] Flash init OK\r\n");
    else
        DBG("[BOOT] Flash not found\r\n");
    */

    rssi_threshold_load();

    LBJ_Log_Init();
    /* 注释保留 (省 Flash + 32B 栈): 启动日志计数打印
    {
        char tmp[32];
        int n = 0;
        memcpy(tmp + n, "[LOG] count=", 13); n += 13;
        n += utoa16(tmp + n, (uint16_t)LBJ_Log_GetCount());
        memcpy(tmp + n, "\r\n", 2); n += 2;
        BLE_SendData((uint8_t *)tmp, (uint16_t)n);
    }
    */

    FlashBurn_Init();

    Key_Init();

    Menu_Init();

    SX1276_Init();
    /* 注释保留 (省 Flash): 芯片检测错误打印
    if (SX1276_Init() != SX1276_OK) {
        DBG("[ERR] SX1276 not found\r\n");
    }
    */

    bit_capture_init();

    POCSAG_Init(on_pocsag_message);

    LBJ_Init(on_lbj_message);

    schedule_init(10);
    schedule_register(10, schedule_task0);
    schedule_register(20, schedule_task1);
    schedule_register(10, Menu_Task);
    schedule_register(10, FlashBurn_Task);
    /* 注释保留 (省 Flash): 启动完成打印
    DBG("[BOOT] Boot complete\r\n");
    */

    while (1) {
        schedule_poll();
    }
}
