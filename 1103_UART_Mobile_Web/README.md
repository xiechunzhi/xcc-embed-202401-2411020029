# 实验七：串口上报与手机网页监测（STM32F407ZET6）

姓名：谢春芝　学号：2411020029

本实验在实验六（USART 校时 + DHT11 + LCD + TIM6 软件时钟 + TIM7 数码管）工程基础上，
增加“开发板上报 → 电脑上位机缓存 → 手机网页监测/校时”的完整通路。

## 目录结构

```
嵌入式实验七/
├── Core/                      固件源码（main.c 内实现文本上报协议）
├── Drivers/                   HAL 库
├── MDK-ARM/
│   └── 07_UART_Telemetry.uvprojx   Keil 工程（AC6 + STM32F4 DFP）
├── 07_UART_Telemetry.ioc      CubeMX 配置
├── host/
│   ├── server.py              上位机：串口接收 + 缓存 + HTTP 服务
│   ├── requirements.txt       依赖（pyserial）
│   └── web/index.html         手机页面
├── Doc/实验报告.md            完整实验报告
└── README.md                  本文件
```

## 一、固件（Keil）

1. 用 Keil 打开 `MDK-ARM/07_UART_Telemetry.uvprojx`，选择 AC6 编译器与 STM32F4 设备包。
2. Rebuild 编译，通过 CMSIS-DAP / SWD 下载到开发板。
3. 保留的硬件连接（沿用实验六）：
   - USART1：PA9(TX)、PA10(RX)，115200 8N1，经板载 USB 串口桥到电脑；
   - DHT11：PC13；LCD：FSMC ILI9341；TIM6：1 s 软件时钟；TIM7：数码管扫描；
   - 调时按键：PE0=时、PE1=分、PE2=秒（上拉，按下低电平）。
4. 采样周期：DHT11 每 2 s 读一次，上电等待 2 s 后才开始，与实验六一致。

固件上行文本消息（均以 LF `\n` 结束）：

| 消息 | 示例 | 含义 |
| --- | --- | --- |
| ENV | `ENV,12,14.2,58.0,OK` | 一次有效采样：序号、温度、湿度 |
| ERR | `ERR,DHT11,3` | 采样失败，不伪装成 0 值 |
| ACK | `ACK,17` | 每收到 1 个下行车节回一次，n 为计数(0~255 回绕) |
| TIME | `TIME,OK` / `TIME,INVALID` | 7 字节日期包的合法性检查结果 |

下行仍为 7 个原始字节：`YY MM DD WEEK HH MM SS`（年取后两位，星期 1~7）。

## 二、上位机（Python）

```bash
cd host
py -m pip install -r requirements.txt      # 安装 pyserial（真实硬件才需要）
py server.py --list                        # 查看可用 COM 口
py server.py --port COM3                   # 真实硬件，端口 8765
py server.py --simulate                    # 软件模拟，无硬件也能完整验证
```

无 pyserial 时仍可用 `--simulate`（模拟模式不依赖串口库）。

HTTP 接口（监听 `0.0.0.0:8765`）：

| 接口 | 作用 |
| --- | --- |
| `GET /` | 手机页面 |
| `GET /api/data` | 缓存与状态（网页每秒读，**不重新打开串口、不重新采样**） |
| `POST /api/sync` | 安排校时任务，立即返回 **202（仅表示已排队）** |

## 三、手机访问与网络方式

服务运行在电脑上，端口固定 8765：

- 同一台电脑浏览器：`http://127.0.0.1:8765/`（回环）
- 手机浏览器：`http://电脑局域网IP:8765/`（局域网）

两种热点方案任选其一（详见实验报告实测记录）：
1. 手机开热点 → 电脑连手机热点 → 电脑获得 IP，手机用该 IP 访问；
2. 电脑开热点 → 手机连电脑热点 → 手机用电脑热点网关 IP 访问。

Windows 查看电脑 IP：`ipconfig`，取 WLAN 的 IPv4 地址。电脑防火墙需放行 8765 端口。

## 四、关键行为

- 传感器失败：保留最近一次有效读数，仅把 sensor_status 标为 FAIL；
- 超过 7 秒无有效样本：`stale=true`；串口断开：`connected=false`，网页不显示“正常”；
- 历史最多 180 条，进程重启即清空；
- 校时：手机点击 → 电脑本地日期时间 → 0xFF 探测补齐边界 → 发 7 字节 → 开发板 `TIME,OK` 确认，
  整个事务 3 秒截止；探测阶段的 INVALID 属正常步骤，只有实际日期包的 TIME 决定成败。
