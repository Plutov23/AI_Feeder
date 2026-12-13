# AI Feeder

基于 ESP32-S3、微信小程序和大模型数据分析的智能宠物喂食器毕业设计。

下次继续开发时，先读 [开发交接](docs/development-handoff.md)，查看当前进度、验收结果、实际接线和恢复步骤。

## 硬件实测

当前联调使用 OLED（SDA GPIO18、SCL GPIO17）、DS1302 与 GPIO13 低电平有效红外传感器。红外状态变化时由串口报告。

DS1302 接 GPIO5（CLK）、GPIO6（DAT）、GPIO7（RST）。联调固件每秒刷新 OLED 时间，每 3 秒在串口打印一次。

SG90 90° 舵机信号线接 `GPIO16`。舵机已在旧引脚配置下通过转角测试。运行舵机测试时，上电后以 45°、80°、45°、10° 循环，每 3 秒输出目标角度和脉宽。烧录前请断开出粮机构，测试时给舵机单独供电并与 ESP32-S3 共地。

固件使用 ESP-IDF 5.3.1。在终端执行：

```bash
cp main/app_config.example.h main/app_config.h
idf.py set-target esp32s3
idf.py build
idf.py -p COM9 flash monitor
```

红外单项测试可使用配置模板。测试联网和 AI 时，请在本地填写 Wi-Fi、OneNET 和 DeepSeek 参数。小程序导入微信开发者工具前，将 `miniapp/config.example.js` 复制为 `miniapp/config.js`；使用自有 AppID 和本地 OneNET 参数联调。

以下章节保留早期规划，硬件和功能范围以本节及实际固件为准。

## 项目目标

- 通过微信小程序查看设备状态并远程控制出粮。
- 按设定时间和克数自动出粮。
- 使用红外传感器统计有效进食次数。
- 采集环境温度与湿度。
- 通过称重传感器测量余粮，并在 OLED 上显示。
- 将设备数据发送到服务端，由大模型生成趋势分析和喂养建议，再展示到小程序。

## 系统组成

```mermaid
flowchart LR
    IR[红外传感器] --> ESP[ESP32-S3]
    TH[温湿度传感器] --> ESP
    Weight[称重传感器 + HX711] --> ESP
    ESP --> Motor[电机与出粮机构]
    ESP --> OLED[OLED 显示屏]
    ESP <-->|MQTT / HTTPS| Cloud[物联网平台与业务后端]
    MiniApp[微信小程序] <-->|HTTPS| Cloud
    Cloud --> LLM[大模型服务]
    LLM --> Cloud
```

## 功能范围

| 模块 | 规划功能 |
| --- | --- |
| 设备控制 | 手动出粮、定时定量出粮、执行结果反馈 |
| 进食检测 | 红外触发、去抖、有效进食事件计数 |
| 环境检测 | 温度、湿度采集与异常提示 |
| 余粮检测 | HX711 称重、克数与百分比换算 |
| 本地显示 | 余粮、温湿度、今日次数、网络状态 |
| 微信小程序 | 状态查看、远程控制、计划管理、历史记录 |
| 数据分析 | 日报、趋势、异常提醒和喂养建议 |

## 仓库规划

```text
AI_Feeder/
├── firmware/        ESP32-S3 固件
├── miniapp/         微信小程序
├── backend/         业务接口、数据存储与大模型调用
├── hardware/        BOM、接线、原理图和结构资料
├── docs/            需求、架构、协议和开发路线
└── tests/           功能、精度和可靠性测试
```

## 文档

- [需求说明](docs/requirements.md)
- [系统架构](docs/architecture.md)
- [通信与数据协议](docs/protocol.md)
- [开发路线图](docs/roadmap.md)
- [硬件规划](hardware/README.md)
- [固件规划](firmware/README.md)
- [小程序规划](miniapp/README.md)
- [后端规划](backend/README.md)

## 与原项目的关系

本项目与 [SmartPetFeeder](https://github.com/Plutov23/SmartPetFeeder) 分开维护。

- 原项目：STM32F103、ESP-01S、MaixCam、OneNET。
- 本项目：ESP32-S3、红外进食检测、独立后端、大模型数据分析。
- 原项目仅作为功能和实现经验参考，不与本项目共享发布版本。

## 当前状态

- [x] 建立独立仓库
- [x] 确定功能范围
- [x] 建立初始架构与协议文档
- [ ] 确定具体硬件型号和引脚
- [ ] 创建 ESP-IDF 工程
- [ ] 创建微信小程序工程
- [ ] 创建后端工程
- [ ] 完成整机联调

## 安全说明

- 大模型 API 密钥、物联网平台密钥和设备密钥不得写入固件或小程序仓库。
- 小程序通过业务后端访问设备，不直接保存高权限平台凭据。
- 电机使用独立供电并与 ESP32-S3 共地。
- 大模型输出只用于数据趋势和喂养建议，不作为医疗诊断依据。
