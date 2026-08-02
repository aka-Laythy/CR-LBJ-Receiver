# CR-LBJ-Receiver — LBJ列车接近预警接收机
基于CH32V005F6P6单片机+SX1276射频模组的POCSAG/LBJ解码接收机，用于接收铁路列车接近预警LBJ信号，通过蓝牙输出解码信息并支持OLED显示、GPS 定位、W25Q64数据记录等。

## 📟 固件说明（./Code）
### 开发工具
* **IDE**: MounRiver Studio II（MRS2）
* **工具链**: RISC-V WCH GCC12
* **MCU**: CH32V005F6P6，32KB Flash / 6KB RAM，48MHz HSI
* **调试**: WCHLINK（SWD单线调试）或BLE蓝牙透传（USART2串口）

### 协议标准
TB/T 3504-2018 第 9.1 节「接近预警信道数据传输协议」。

## 🖨️ Hardware — 硬件设计
### 硬件平台
|项目|规格|
|-|-|
|**MCU**|CH32V005F6P6|
|**射频**|安信可RA-01H（SX1276）模组|
|**蓝牙**|XY-MBO35A BLE|
|**GPS**|DX-GP21 GNSS模组|
|**存储**|W25Q64 SPI Flash|
|**显示**|128×64 OLED|
|**按键**|轻触按键|

### 电源
5V USB type-C输入，采用TP4056充电保护芯片，电池为3.7V 802550 1000mAh软包电池（适配PCB背面，位置刚好）。采用ME6118A33B3G LDO降压到3.3V给整个系统供电。

## ⚠️ 免责声明

本项目仅用于技术学习与研究，不得用于任何违反铁路安全规定的用途。使用前请遵守当地法律法规。

