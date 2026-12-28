# 基于 STM32 的智能图书馆管理系统

基于 STM32F103ZET6 独立完成的智能图书馆管理系统：RC522 读者/图书双卡会话式借还，覆盖借还、续借、预约、逾期计费、欠款冻结与图书六态，全部场景真实板测通过。

## 技术栈

- MCU：STM32F103ZET6（HAL 库，STM32CubeIDE）
- 读卡：RC522（SPI）
- 显示：TFT-LCD（FSMC）
- 存储：SDIO + FatFs（TF 卡）、片内 Flash A/B 双页持久化
- 通信：ESP8266 + MQTT（自拼报文、离线队列、指数退避）
- 安全：AES-128-CTR 加密、HMAC-SHA256 脱敏
- 导航：30×11 室内地图 BFS 最短路

## 功能特性

- 读者/图书双卡会话式借还状态机：借还、续借、预约、逾期计费、欠款冻结、图书六态
- 片内 Flash A/B 双页 + CRC + 版本号实现掉电持久化，业务载荷 AES-128-CTR 加密
- 自拼 MQTT 报文 + 8 条离线队列 + 指数退避，断网补传，事件读者号 HMAC 脱敏
- SDIO + FatFs 挂载 TF 卡，刷卡日志/导航日志/数据备份三文件，PC 端 8 项自动验收
- 30×11 室内地图 BFS 最短路导航，LCD 实时显示分段路径

## 目录结构

```
step1_led_uart/
├── Core/Inc/            # 头文件：状态机、加密、MQTT、导航、存储、读卡、显示
├── Core/Src/            # 源码：业务逻辑与驱动实现
│   ├── loan_service.c   # 借还/续借/预约/逾期/欠款/图书六态状态机
│   ├── loan_storage.c   # Flash A/B 双页 + CRC + 版本号持久化
│   ├── mqtt_app.c       # MQTT 业务与离线队列、指数退避
│   ├── mqtt_pack.c      # 自拼 MQTT 报文
│   ├── aes_crypto.c     # AES-128-CTR
│   ├── hmac_crypto.c    # HMAC-SHA256
│   ├── library_nav.c    # BFS 最短路导航
│   ├── sdcard.c         # SDIO + FatFs
│   ├── rc522.c          # 读卡
│   └── ...
├── Drivers/             # STM32 HAL 库与 CMSIS
├── step1_led_uart.ioc   # STM32CubeMX 配置
└── STM32F103ZETX_FLASH.ld
```

## 构建

1. 使用 STM32CubeIDE 导入工程。
2. 目标板：正点原子精英 STM32F103ZET6（或兼容板）。
3. 编译烧录后按 LCD 提示操作，刷读者卡与图书卡进行借还测试。
