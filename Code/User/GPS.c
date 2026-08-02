#include "GPS.h"
#include <string.h>

extern volatile uint32_t tick_ms;

/*=============================================================================
 * 行缓冲区：ISR 中按 $...\n 组帧，供 GPS_ParseNMEA 解析
 *===========================================================================*/
#define GPS_LINE_BUF_SIZE  128
static volatile char     gps_line_buf[GPS_LINE_BUF_SIZE];
static volatile uint16_t gps_line_idx = 0;
static volatile bool     gps_line_ready = false;

/*=============================================================================
 * 全局缓冲器：保存上一次有效解析结果
 *===========================================================================*/
static volatile GPS_Data_TypeDef gps_data_buffer = {0};
static volatile bool             gps_data_valid   = false;
static volatile uint32_t         gps_last_rx_time = 0;
static volatile uint32_t         gps_isr_count = 0;
static volatile uint32_t         gps_line_ready_count = 0;

/*=============================================================================
 * @brief   GPS / USART1 初始化
 * @note    配置 PD5(TX)、PD6(RX) 为 USART1 复用功能，115200-8-N1
 *          仅使能 RXNE 中断，GPS 模组无需发送命令。
 *===========================================================================*/
void GPS_Init(void)
{
    GPIO_InitTypeDef  GPIO_InitStructure = {0};
    USART_InitTypeDef USART_InitStructure = {0};
    NVIC_InitTypeDef  NVIC_InitStructure = {0};

    RCC_PB2PeriphClockCmd(RCC_PB2Periph_GPIOD | RCC_PB2Periph_USART1, ENABLE);

    GPIO_InitStructure.GPIO_Pin   = GPIO_Pin_5;
    GPIO_InitStructure.GPIO_Speed = GPIO_Speed_30MHz;
    GPIO_InitStructure.GPIO_Mode  = GPIO_Mode_AF_PP;
    GPIO_Init(GPIOD, &GPIO_InitStructure);

    GPIO_InitStructure.GPIO_Pin  = GPIO_Pin_6;
    GPIO_InitStructure.GPIO_Mode = GPIO_Mode_IN_FLOATING;
    GPIO_Init(GPIOD, &GPIO_InitStructure);

    USART_InitStructure.USART_BaudRate            = 115200;
    USART_InitStructure.USART_WordLength          = USART_WordLength_8b;
    USART_InitStructure.USART_StopBits            = USART_StopBits_1;
    USART_InitStructure.USART_Parity              = USART_Parity_No;
    USART_InitStructure.USART_HardwareFlowControl = USART_HardwareFlowControl_None;
    USART_InitStructure.USART_Mode                = USART_Mode_Tx | USART_Mode_Rx;
    USART_Init(USART1, &USART_InitStructure);

    NVIC_InitStructure.NVIC_IRQChannel                   = USART1_IRQn;
    NVIC_InitStructure.NVIC_IRQChannelPreemptionPriority = 1;
    NVIC_InitStructure.NVIC_IRQChannelSubPriority        = 1;
    NVIC_InitStructure.NVIC_IRQChannelCmd                = ENABLE;
    NVIC_Init(&NVIC_InitStructure);

    USART_ITConfig(USART1, USART_IT_RXNE, ENABLE);
    USART_Cmd(USART1, ENABLE);
}

/*=============================================================================
 * NMEA 坐标字符串 → 微度（degrees × 1e6），无浮点运算
 * 输入：NMEA 格式 "DDDMM.MMMM"（如 "3723.2475"）
 * 输出：37 + 23.2475/60 = 37.387458 → 37387458
 *===========================================================================*/
static int32_t nmea_to_udeg(const char *str)
{
    const char *p = str;
    int32_t int_part = 0;
    while (*p >= '0' && *p <= '9') {
        int_part = int_part * 10 + (*p - '0');
        p++;
    }
    int32_t deg     = int_part / 100;
    int32_t min_int = int_part % 100;

    int32_t min_frac = 0;
    int32_t frac_mul = 1000000;
    if (*p == '.') {
        p++;
        while (*p >= '0' && *p <= '9' && frac_mul > 1) {
            min_frac = min_frac * 10 + (*p - '0');
            frac_mul /= 10;
            p++;
        }
    }
    return deg * 1000000 + (min_int * 1000000 + min_frac * frac_mul) / 60;
}

/*=============================================================================
 * 内部辅助函数：解析 GGA 语句
 * 格式：$GPGGA,time,lat,N,lon,E,quality,numSats,HDOP,alt,M,sep,M,,*cs
 *===========================================================================*/
static bool parse_GGA(const char *buf, GPS_Data_TypeDef *data)
{
    const char *gga = strstr(buf, "$GPGGA");
    if (!gga) gga = strstr(buf, "$GNGGA");
    if (!gga) return false;

    const char *line_end = strchr(gga, '\n');
    if (!line_end) line_end = strchr(gga, '\r');
    if (!line_end) line_end = gga + strlen(gga);

    const char *p = gga;
    int comma_count = 0;
    char lat_str[16] = {0};
    char lon_str[16] = {0};
    char lat_dir = 0;
    char lon_dir = 0;
    char fix_quality = '0';

    while (*p && p < line_end) {
        if (*p == ',') {
            comma_count++;
            p++;
            const char *field_start = p;
            int field_len = 0;
            while (*p && p < line_end && *p != ',' && *p != '*') {
                p++;
                field_len++;
            }
            switch (comma_count) {
                case 2:
                    if (field_len > 0 && field_len < 16) {
                        memcpy(lat_str, field_start, field_len);
                        lat_str[field_len] = '\0';
                    }
                    break;
                case 3:
                    if (field_len > 0) lat_dir = *field_start;
                    break;
                case 4:
                    if (field_len > 0 && field_len < 16) {
                        memcpy(lon_str, field_start, field_len);
                        lon_str[field_len] = '\0';
                    }
                    break;
                case 5:
                    if (field_len > 0) lon_dir = *field_start;
                    break;
                case 6:
                    if (field_len > 0) fix_quality = *field_start;
                    break;
            }
        } else {
            p++;
        }
    }

    if (lat_str[0] == 0 || lon_str[0] == 0 ||
        (lat_dir != 'N' && lat_dir != 'S') ||
        (lon_dir != 'E' && lon_dir != 'W')) {
        return false;
    }

    data->latitude  = nmea_to_udeg(lat_str);
    data->lat_dir   = lat_dir;
    data->longitude = nmea_to_udeg(lon_str);
    data->lon_dir   = lon_dir;
    data->valid = (fix_quality >= '1');

    return data->valid;
}

/*=============================================================================
 * 内部辅助函数：解析 RMC 语句
 * 格式：$GPRMC,time,status,lat,N,lon,E,speed,course,date,magvar,magdir,*cs
 *===========================================================================*/
static bool parse_RMC(const char *buf, GPS_Data_TypeDef *data)
{
    const char *rmc = strstr(buf, "$GPRMC");
    if (!rmc) rmc = strstr(buf, "$GNRMC");
    if (!rmc) return false;

    const char *line_end = strchr(rmc, '\n');
    if (!line_end) line_end = strchr(rmc, '\r');
    if (!line_end) line_end = rmc + strlen(rmc);

    const char *p = rmc;
    int comma_count = 0;
    char time_str[16] = {0};
    char status = 0;
    char lat_str[16] = {0};
    char lon_str[16] = {0};
    char lat_dir = 0;
    char lon_dir = 0;
    char date_str[16] = {0};

    while (*p && p < line_end) {
        if (*p == ',') {
            comma_count++;
            p++;
            const char *field_start = p;
            int field_len = 0;
            while (*p && p < line_end && *p != ',' && *p != '*') {
                p++;
                field_len++;
            }
            switch (comma_count) {
                case 1:
                    if (field_len >= 6 && field_len < 16) {
                        memcpy(time_str, field_start, field_len);
                        time_str[field_len] = '\0';
                    }
                    break;
                case 2:
                    if (field_len > 0) status = *field_start;
                    break;
                case 3:
                    if (field_len > 0 && field_len < 16) {
                        memcpy(lat_str, field_start, field_len);
                        lat_str[field_len] = '\0';
                    }
                    break;
                case 4:
                    if (field_len > 0) lat_dir = *field_start;
                    break;
                case 5:
                    if (field_len > 0 && field_len < 16) {
                        memcpy(lon_str, field_start, field_len);
                        lon_str[field_len] = '\0';
                    }
                    break;
                case 6:
                    if (field_len > 0) lon_dir = *field_start;
                    break;
                case 9:
                    if (field_len >= 6 && field_len < 16) {
                        memcpy(date_str, field_start, field_len);
                        date_str[field_len] = '\0';
                    }
                    break;
            }
        } else {
            p++;
        }
    }

    if (time_str[0] == 0 || date_str[0] == 0) return false;
    if (status == 'A') {
        if (lat_str[0] == 0 || lon_str[0] == 0 ||
            (lat_dir != 'N' && lat_dir != 'S') ||
            (lon_dir != 'E' && lon_dir != 'W')) return false;
    }

    int utc_hour = (time_str[0] - '0') * 10 + (time_str[1] - '0');
    int utc_min  = (time_str[2] - '0') * 10 + (time_str[3] - '0');
    int utc_sec  = (time_str[4] - '0') * 10 + (time_str[5] - '0');

    int utc_day   = (date_str[0] - '0') * 10 + (date_str[1] - '0');
    int utc_month = (date_str[2] - '0') * 10 + (date_str[3] - '0');
    int utc_year  = 2000 + (date_str[4] - '0') * 10 + (date_str[5] - '0');

    {
        int days = 0;
        for (int y = 1970; y < utc_year; y++) {
            days += 365;
            if ((y % 4 == 0 && y % 100 != 0) || (y % 400 == 0)) days++;
        }
        int dim[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if ((utc_year % 4 == 0 && utc_year % 100 != 0) || (utc_year % 400 == 0)) dim[2] = 29;
        for (int m = 1; m < utc_month; m++) {
            days += dim[m];
        }
        days += utc_day - 1;
        data->timestamp = (uint32_t)days * 86400 + utc_hour * 3600 + utc_min * 60 + utc_sec;
    }

    int beijing_hour = utc_hour + 8;
    int beijing_day = utc_day;
    int beijing_month = utc_month;
    int beijing_year = utc_year;

    if (beijing_hour >= 24) {
        beijing_hour -= 24;
        beijing_day++;

        int days_in_month[] = {0, 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
        if ((beijing_year % 4 == 0 && beijing_year % 100 != 0) || (beijing_year % 400 == 0)) {
            days_in_month[2] = 29;
        }

        if (beijing_day > days_in_month[beijing_month]) {
            beijing_day = 1;
            beijing_month++;
            if (beijing_month > 12) {
                beijing_month = 1;
                beijing_year++;
            }
        }
    }

    data->year   = beijing_year;
    data->month  = beijing_month;
    data->day    = beijing_day;
    data->hour   = beijing_hour;
    data->minute = utc_min;
    data->second = utc_sec;
    data->valid  = (status == 'A');

    data->latitude  = nmea_to_udeg(lat_str);
    data->lat_dir   = lat_dir;
    data->longitude = nmea_to_udeg(lon_str);
    data->lon_dir   = lon_dir;

    return true;
}

/*=============================================================================
 * @brief   解析 NMEA 数据
 * @note    从 gps_line_buf 取一行，依次尝试 RMC → GGA 解析。
 *          每 10ms 在 schedule_task0 中调用一次。
 *===========================================================================*/
void GPS_ParseNMEA(void)
{
    if (gps_line_idx > 0 && (tick_ms - gps_last_rx_time) > 100) {
        __disable_irq();
        gps_line_buf[gps_line_idx] = '\0';
        gps_line_ready = true;
        gps_line_idx = 0;
        __enable_irq();
    }

    if (!gps_line_ready) return;

    char line[GPS_LINE_BUF_SIZE];
    __disable_irq();
    memcpy((void*)line, (void*)gps_line_buf, GPS_LINE_BUF_SIZE);
    gps_line_ready = false;
    __enable_irq();

    GPS_Data_TypeDef temp_data = {0};
    if (parse_RMC(line, &temp_data)) {
        __disable_irq();
        gps_data_buffer = temp_data;
        gps_data_valid = true;
        __enable_irq();

        GPS_Data_TypeDef gga_data = {0};
        if (parse_GGA(line, &gga_data)) {
            __disable_irq();
            gps_data_buffer.valid = gga_data.valid;
            __enable_irq();
        }
        return;
    }

    if (parse_GGA(line, &temp_data)) {
        __disable_irq();
        gps_data_buffer = temp_data;
        gps_data_valid = true;
        __enable_irq();
        return;
    }
}

/*=============================================================================
 * @brief   获取最新有效数据
 *===========================================================================*/
bool GPS_GetLatestData(GPS_Data_TypeDef *data)
{
    bool ret;
    __disable_irq();
    if (gps_data_valid) {
        *data = gps_data_buffer;
        ret = true;
    } else {
        ret = false;
    }
    __enable_irq();
    return ret;
}

/*=============================================================================
 * @brief   清除缓冲数据
 *===========================================================================*/
void GPS_ClearData(void)
{
    __disable_irq();
    gps_data_valid = false;
    memset((void*)&gps_data_buffer, 0, sizeof(gps_data_buffer));
    __enable_irq();
}

/*=============================================================================
 * @brief   USART1 中断服务函数
 * @note    仅 RXNE：存入 gps_line_buf 按 $...\n 组帧。
 *          TXE 未启用（GPS 模组无需发送命令）。
 *===========================================================================*/
void USART1_IRQHandler(void) __attribute__((interrupt("WCH-Interrupt-fast")));
void USART1_IRQHandler(void)
{
    if (USART_GetITStatus(USART1, USART_IT_RXNE) != RESET) {
        uint8_t byte = (uint8_t)USART_ReceiveData(USART1);
        gps_isr_count++;

        if (!gps_line_ready) {
            if (byte == '\n' || byte == '\r') gps_line_ready_count++;
            if (byte == '$') {
                gps_line_idx = 0;
            }
            if (byte == '\n' || byte == '\r') {
                if (gps_line_idx > 0) {
                    gps_line_buf[gps_line_idx] = '\0';
                    gps_line_ready = true;
                }
                gps_line_idx = 0;
            } else if (gps_line_idx < GPS_LINE_BUF_SIZE - 1) {
                gps_line_buf[gps_line_idx++] = (char)byte;
            } else {
                gps_line_idx = 0;
            }
        }
        gps_last_rx_time = tick_ms;
    }
}
