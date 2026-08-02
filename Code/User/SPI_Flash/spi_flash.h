#ifndef __SPI_FLASH_H
#define __SPI_FLASH_H

#include <stdint.h>
#include <stdbool.h>

/* W25Q64 JEDEC ID = 0xEF, 0x40, 0x17 */
#define SPI_FLASH_JEDEC_MF          0xEF  /* Winbond */
#define SPI_FLASH_JEDEC_TYPE        0x40  /* W25Q64 */
#define SPI_FLASH_JEDEC_CAP         0x17  /* 64Mbit */

/* 容量 */
#define SPI_FLASH_PAGE_SIZE         256
#define SPI_FLASH_SECTOR_SIZE       4096
#define SPI_FLASH_BLOCK32_SIZE      32768
#define SPI_FLASH_BLOCK64_SIZE      65536
#define SPI_FLASH_TOTAL_SIZE        (8 * 1024 * 1024) /* 8MB */

/* 指令 */
#define CMD_WRITE_ENABLE           0x06
#define CMD_WRITE_DISABLE          0x04
#define CMD_READ_STATUS1           0x05
#define CMD_WRITE_STATUS1          0x01
#define CMD_READ_DATA              0x03
#define CMD_FAST_READ              0x0B
#define CMD_PAGE_PROGRAM           0x02
#define CMD_SECTOR_ERASE           0x20
#define CMD_BLOCK32_ERASE          0x52
#define CMD_BLOCK64_ERASE          0xD8
#define CMD_CHIP_ERASE             0xC7
#define CMD_POWER_DOWN             0xB9
#define CMD_RELEASE_PD_ID          0xAB
#define CMD_READ_JEDEC_ID          0x9F

/* 存储分区 */
#define FLASH_PART_CONFIG_ADDR     0x000000
#define FLASH_PART_CONFIG_SIZE     0x004000     /* 16 KB */

#define FLASH_PART_RESERVED_ADDR   0x004000
#define FLASH_PART_RESERVED_SIZE   0x100000     /* 1 MB */

#define FLASH_PART_FONT_ADDR       0x104000
#define FLASH_PART_FONT_SIZE       0x100000     /* 1 MB */

/* LBJ 分区 (W25Q64_分区规划.md) */
#define FLASH_PART_LBJ_ADDR        0x504000
#define FLASH_PART_LBJ_SIZE       (SPI_FLASH_TOTAL_SIZE - FLASH_PART_LBJ_ADDR)  /* 3,129,344 B */
#define LBJ_LOG_PAGE_COUNT         ((FLASH_PART_LBJ_SIZE - 256) / SPI_FLASH_PAGE_SIZE)  /* 12,224 页 */
#define LBJ_LOG_MAX_RECORDS       (LBJ_LOG_PAGE_COUNT * 2)                       /* 24,448 条 */

/* 目录在分区起始 0x504000 */
#define LBJ_LOG_DIR_OFFSET         0
/* 记录区从分区起始+256字节处开始（同一页的后半部分） */
#define LBJ_LOG_RECORDS_OFFSET     256
/* 每条记录字节数（不含页内填充） */
#define LBJ_LOG_RECORD_SIZE        114

#define FLASH_SECTOR_ALIGN(addr)   ((addr) & ~(SPI_FLASH_SECTOR_SIZE - 1))

/* RSSI 阈值存储 (位于配置分区第二个扇区起始, 避免被 BW config 擦除波及) */
#define FLASH_PART_THRESHOLD_ADDR   0x001000
#define THRESHOLD_CONFIG_MAGIC      0x52535448  /* "RSTH" */

/* 配置分区数据结构 (FLASH_PART_CONFIG_ADDR = 0x000000) */
#define CONFIG_MAGIC            0x53584257  /* "SXBW" */
#define CONFIG_OFFSET_MAGIC     0
#define CONFIG_OFFSET_VERSION   4
#define CONFIG_OFFSET_RXBW      5
#define CONFIG_OFFSET_AFCBW     6
#define CONFIG_OFFSET_CHECKSUM  7
#define CONFIG_DATA_SIZE        8

bool     SPI_Flash_Init(void);
bool     SPI_Flash_ReadID(uint8_t *mf, uint8_t *type, uint8_t *cap);
uint32_t SPI_Flash_ReadJedecID(void);
void     SPI_Flash_ReadData(uint32_t addr, uint8_t *buf, uint32_t len);
bool     SPI_Flash_PageProgram(uint32_t addr, const uint8_t *data, uint16_t len);
bool     SPI_Flash_SectorErase(uint32_t addr);
bool     SPI_Flash_Block64Erase(uint32_t addr);
bool     SPI_Flash_ChipErase(void);
void     SPI_Flash_WriteEnable(void);
void     SPI_Flash_WaitBusy(void);
bool     SPI_Flash_Write(uint32_t addr, const uint8_t *data, uint32_t len);
bool     SPI_Flash_EraseRange(uint32_t addr, uint32_t size);

/* 字库读取辅助 */
void     SPI_Flash_ReadFontGB2312(uint16_t code, uint8_t *buf);

/* 字模格式转换: HZK16 row-major → OLED column-major (就地转换32字节) */
void     HZK16_To_OLED(uint8_t *buf);

#endif
