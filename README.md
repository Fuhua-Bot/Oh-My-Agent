# Oh-My-Agent

AI Agent 桌面状态监控终端 —— 一块小小的 ESP32 屏，实时盯着你所有机器上跑的 AI Agent（Claude Code / Codex CLI / Gemini CLI…）。

```
┌─────────────────────────────────────────────┐
│ 机器 A (你的 PC)      机器 B (GPU 服务器)    │
│  Claude Code ──┐       Claude Code ──┐      │
│  (hooks 事件)  │       (hooks 事件)  │      │
│                ▼                       ▼     │
│         reporter daemon         reporter    │
│                │                daemon      │
│                └───────┬───────┘            │
│                        ▼                    │
│                  MQTT broker                │
│                        │ Wi-Fi (eduroam OK) │
│                        ▼                    │
│              ┌──────────────────┐           │
│              │  T-Display-C5    │           │
│              │  4 张状态卡片     │           │
│              └──────────────────┘           │
└─────────────────────────────────────────────┘
```

## 状态与颜色

| 状态 | 含义 | 颜色 |
|---|---|---|
| RUNNING | 生成回复中 | 绿 |
| TOOLING | 调用工具（Bash/Edit/Write…）| 青 |
| WAITING | 等待用户确认/授权 | 黄 |
| IDLE | 回复完成 | 灰 |
| OFFLINE | 会话结束 / reporter 掉线 | 深灰 |

判活机制：reporter 每 25s 心跳重发；单卡 90s 无消息 → OFFLINE；死会话 10 分钟后自动回收槽位；reporter 进程意外死亡时 broker 立即广播遗嘱（LWT），卡片秒转 OFFLINE。

## 仓库结构

```
├── firmware/                 # ESP32-C5 固件（PlatformIO + LVGL 9）
│   ├── agentmon_mqtt/        #   主固件：Wi-Fi(eduroam) + MQTT + 4 卡片 UI
│   ├── agentmon_usb/         #   简化版：USB 串口直连（免网络）
│   └── eduroam_test/         #   WPA2-Enterprise 连网验证工具
├── reporter/                 # PC / 服务器侧（Python 3.8+，仅需 paho-mqtt）
│   ├── agentmon_daemon.py    #   常驻 daemon：hook 事件 → MQTT（心跳+遗嘱）
│   ├── agentmon_send.py      #   hook 薄客户端（UDP → daemon，毫秒级）
│   ├── install.sh            #   Linux 一键部署（systemd 自启）
│   └── README_CN.md          #   详细文档 + 远程服务器部署指南
├── lib/                      # LVGL 9.2.0（已裁剪）+ esp_lcd_st7789 + lv_conf.h
├── board/                    # LilyGO T-Display-C5 板卡定义
├── test/                     # 串口调试脚本（注意 DTR/RTS 坑，见注释）
└── docs/hardware-CN.md       # 硬件调试记录与引脚表
```

## 快速开始

### 1. 烧录固件（T-Display-C5）

```bash
# 复制配置模板并填入你的 WiFi 与 broker（此文件不入库）
cp firmware/agentmon_mqtt/agentmon_mqtt_config.h.example \
   firmware/agentmon_mqtt/agentmon_mqtt_config.h

pio run -e agentmon_mqtt -t upload          # 板子插 USB，自动检测端口
```

校园 eduroam（WPA2-Enterprise PEAP/MSCHAPv2）开箱即用；普通家庭 WiFi 改用
`WiFi.begin(ssid, password)` 即可（参考 `firmware/eduroam_test`）。

### 2. 起 broker（任意可达机器，开发用 Mosquitto）

```bash
mosquitto -c reporter/mosquitto_agentmon.conf   # 监听 0.0.0.0:1884
```

> 开发配置是 `allow_anonymous`。暴露公网前务必加密码认证/TLS。

### 3. 部署 reporter 到跑 Agent 的机器

**Linux 服务器**：

```bash
scp -r reporter/ user@server:~/agentmon-src/
ssh user@server "cd ~/agentmon-src/reporter && chmod +x install.sh && ./install.sh <broker-ip> 1884"
```

install.sh 会安装 systemd 服务并打印 Claude Code hooks 配置，把它合并进
`~/.claude/settings.json` 后，该机器上每个 claude 会话都会实时上屏。

**Windows 开发机**：直接 `python reporter/agentmon_daemon.py --broker <ip>`，
hooks 配置见 `reporter/README_CN.md`。

### 4. 完成

在任意机器上开一个 claude 会话，屏幕上出现卡片，收工。

## 硬件

- [LilyGO T-Display-C5](https://github.com/Xinyuan-LilyGO/T-Display-C5)（ESP32-C5，16MB Flash / 8MB PSRAM，1.14" 320×170 ST7789）
- 任何 ESP32-C5/C3 板 + ST7789 屏均可移植（改引脚宏即可）

## 开发笔记（踩坑记录）

- **LVGL 9 非线程安全**：MQTT 回调线程只写数据+脏标志，渲染全部收敛到主循环线程
- **TFT 残影**：整屏大缓冲的 flush 会因 DMA 私有缓冲分配失败而丢帧，改用条带渲染缓冲（320×32）+ 周期性全屏重绘兜底
- **ESP32-C5 串口**：pyserial 打开前必须释放 DTR/RTS，否则芯片被踹进下载模式
- 更多：`reporter/README_CN.md`、`docs/hardware-CN.md`

## Roadmap

- [ ] Codex CLI / Gemini CLI 适配器（目前支持 Claude Code）
- [ ] broker 生产化（密码认证 + TLS）
- [ ] 更多卡片（6-8 个 Agent）与翻页
- [ ] 外壳 3D 打印文件

## License

MIT（LVGL 以其自带 LICENCE.txt 分发）
