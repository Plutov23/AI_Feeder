# AI喂食器硬件模块框架

当前演示固件启用联网模式（`FEEDER_PERIPHERALS_ONLY=0`）。

## 普通模式模块

| 模块 | 驱动文件 | 默认状态 | 用途 |
| --- | --- | --- | --- |
| HX711 | `main/drivers/hx711.*` | 可选接入 | 独立采样、首次空秤去皮、有效值上报 |
| DS1302 | `main/drivers/ds1302.*` | 启用 | 每秒采样，每 3 秒打印时间 |
| 红外传感器 | `main/drivers/ir_sensor.*` | 启用 | 防抖、状态读取和进食事件计数 |
| SSD1306 OLED | `main/drivers/oled_ssd1306.*` | 启用 | 每秒显示 RTC 时间 |
| 舵机 | `main/drivers/servo.*` | 启用 | GPIO16，响应手动和定时出粮 |

所有模块由 `main/hardware/feeder_hardware.*` 统一初始化和测试。联网、OneNET和DeepSeek代码仍保留在 `main/main.c`。

## 串口调试日志

在 ESP-IDF Monitor 或串口工具中用 115200 波特率查看。项目日志统一通过 `main/feeder_log.h` 输出，按模块标签区分正常信息（I）、警告（W）和错误（E）。

| 标签 | 主要记录 |
| --- | --- |
| `SYSTEM`、`HW` | 上电或复位原因、外设开关、调试任务启动 |
| `SERVO`、`FEED` | 舵机目标角度与脉宽、单次出粮动作开始与结果 |
| `DS1302` | 开机校时、读取或设置时间。模块启用后报告实际时间 |
| `IR`、`HX711` | 红外状态和累计次数、称重读值和去皮结果 |
| `WIFI`、`ONENET`、`DEEPSEEK` | 连接、下行指令、上报和分析状态 |

```text
I (120) SYSTEM: 系统 | 启动 | 原因=上电, reset=1
I (132) SERVO: 舵机 | 初始化完成 | SG90, GPIO16, 目标角度=45°, 脉宽=1500 us
I (1132) DS1302: DS1302 | 读取时间 | 2026-11-25 21:00:01
```

以上是格式示例。DS1302 提供时间；后续接入定时判断时，到点触发和出粮结果归到 `FEED` 标签。舵机日志里的角度和脉宽是已发送的目标值。

## 暂定引脚

| 模块 | 信号 | ESP32-S3 GPIO |
| --- | --- | ---: |
| HX711 | DOUT | 9 |
| HX711 | SCK | 10 |
| OLED | SDA | 18 |
| OLED | SCL | 17 |
| DS1302 | CE/RST | 7 |
| DS1302 | SCLK | 5 |
| DS1302 | IO | 6 |
| 红外传感器 | OUT | 13 |
| 舵机 | PWM | 16 |

GPIO10 预留给 HX711 SCK。

引脚集中定义在：

```text
main/hardware/feeder_board_config.h
```

硬件接线变化时只修改这个文件。

## 逐个模块调试

首次接线时，不要一次启用全部模块。在 `feeder_board_config.h` 中每次只把一个开关改成 `1`：

```c
#define FEEDER_ENABLE_HX711 1
#define FEEDER_ENABLE_DS1302 0
#define FEEDER_ENABLE_IR_SENSOR 0
#define FEEDER_ENABLE_OLED 0
#define FEEDER_ENABLE_SERVO 0
```

烧录并确认当前模块正常后，再关闭它并启用下一个模块。全部模块分别通过后才一起启用。

## HX711调试

1. 断电接线。HX711 的 `DT / DOUT` 接 `GPIO9`，`SCK / CLK` 接 `GPIO10`，`GND` 接开发板 `GND`。支持单路 3.3 V 供电的模块，`VCC` 接 `3V3`；若模块标有独立逻辑电源，逻辑侧使用 3.3 V，模拟侧按模块说明供电。
2. 四线称重传感器按线序表接 HX711 的 `E+`、`E−`、`A+`、`A−`。通道 A 接测量信号，E 端给传感器桥路供电。
3. 空秤上电，打开之前烧录使用的 USB 转串口，波特率 115200。自动去皮后显示 0.00 g，随后每秒打印克数。初始用 `FEEDER_HX711_SCALE` 估算，绝对值小于 0.5 g 显示为零。
4. 要校准精度时，放好已知重量并等它稳定。比如砝码是 100 g，在串口发送 `c 100` 并回车。当前标定系数在本次运行内有效。
5. 需要重新归零时清空秤台，发送 `t` 并回车。

若持续报等待 DOUT 超时，检查供电、共地和 DOUT/SCK 线序。恢复正常固件时将 `FEEDER_HX711_TEST_ONLY` 设为 `0`。

## DS1302调试

串口使用 115200 波特率。RTC 保留有效时间；读数无效时使用固件编译时间初始化。

## 红外传感器调试

启用 `FEEDER_ENABLE_IR_SENSOR` 后，每次稳定遮挡计为一次事件。默认按低电平有效，并设置80毫秒防抖。如果模块为高电平有效，修改：

```c
#define FEEDER_IR_ACTIVE_LEVEL 1
```

## OLED调试

驱动默认配置为SSD1306、128x64、I2C地址 `0x3C`。启用后显示标题、重量、红外计数和时间。

## 舵机调试

SG90 按 0–90° 位置舵机配置，测试采用 50 Hz、1000–2000 µs 的初始标定范围。首次测试先断开出粮机构，将舵机信号线接 `GPIO16`。上电后从中位 45° 开始，每 3 秒按 45°、80°、45°、10° 循环。打开 115200 波特率串口查看目标角度和脉宽设置值。

测试完将 `FEEDER_SERVO_AUTO_TEST` 设为 `0` 后重新烧录。普通模式开机移到关闭角度，确认机构安全后可调用：

```c
feeder_hardware_dispense_once();
```

按舵机额定电压使用外部电源，并将电源负极接到 ESP32-S3 的 GND。
