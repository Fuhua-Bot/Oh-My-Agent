# AgentMon Reporter（Claude Code → MQTT → ESP32）

把本机/远程服务器上 Claude Code 会话状态实时推送到 T-Display-C5（固件：`examples/agentmon_mqtt`）。

## 架构

```
Claude Code hooks ──> agentmon_send.py ──UDP──> agentmon_daemon.py ──MQTT──> Mosquitto broker
 (7 个事件)          (薄客户端, ~30ms)    127.0.0.1:39771   (常驻进程)      agentmon/v1/#   │
                                                                                           │ Wi-Fi (eduroam)
                                                                                           v
                                                                              ESP32-C5 4 卡片 LVGL UI
```

- `agentmon_send.py` — hook 薄客户端：读 stdin，发一个 UDP 包给 daemon，全部错误吞掉（绝不阻塞 agent）
- `agentmon_daemon.py` — 常驻 daemon：UDP 监听 → 发布 MQTT retained 消息；每 25s 心跳重发活跃会话；连接时注册 LWT 遗嘱（daemon 异常死亡 → broker 立即广播 will，设备瞬间显示 OFFLINE）
- `agentmon_reporter.py` — 早期 USB 直连版（hook → 串口），保留作单机调试工具
- `mosquitto_agentmon.conf` — 开发用 broker 配置（1884 端口，**allow_anonymous 仅限内网开发**，生产需密码/TLS）
- `events.log` — 事件流水（调试用，可随时删）

## MQTT 主题（协议 v1）

| 主题 | 说明 |
| --- | --- |
| `agentmon/v1/status/<host>/<sid>` | 会话状态，retained（设备重启/重订阅即恢复） |
| `agentmon/v1/will/<host>` | daemon 遗嘱，retained；该 host 的全部卡片转 OFFLINE |

消息体：

```json
{"v":1,"agent":"claude-code","host":"PC名","sid":"会话8位","state":"RUNNING","detail":"...","ts":1732620000}
```

## 状态映射

| Claude Code 事件 | AgentMon 状态 | 屏幕颜色 |
| --- | --- | --- |
| UserPromptSubmit | RUNNING（提示词摘要）| 绿 |
| PreToolUse | TOOLING（工具名+参数摘要）| 青 |
| PostToolUse | RUNNING | 绿 |
| Notification | WAITING | 黄 |
| Stop | IDLE | 灰 |
| SessionStart / SessionEnd | ONLINE / OFFLINE | 灰 / 深灰 |

设备侧判活：单卡 90s 无消息 → OFFLINE（心跳 25s）；MQTT 60s 无任何流量 → 强制重连自愈。

## 命令

```bash
# 启动开发 broker（Windows，自定义端口避开系统服务）
mosquitto -c reporter/mosquitto_agentmon.conf

# 启动 daemon（默认 broker 127.0.0.1:1884）
python reporter/agentmon_daemon.py

# 远程服务器上跑（指向可达的 broker）
python reporter/agentmon_daemon.py --broker <broker-ip> --port 1884

# 手动注入状态（测试）
python reporter/agentmon_send.py   # 从 stdin 读 hook JSON

# 模拟远程 Agent（测试多卡片）
mosquitto_pub -h <broker> -p 1884 -r -t "agentmon/v1/status/gpu-01/aa11bb22" \
  -m '{"v":1,"agent":"codex","host":"gpu-01","sid":"aa11bb22","state":"TOOLING","detail":"Bash: pytest","ts":0}'

# 清除残留的 retained will（调试）
mosquitto_pub -h <broker> -p 1884 -r -n -t "agentmon/v1/will/<host>"
```

## 部署到远程服务器（真机）

任一台跑 Claude Code 的机器，只要网络能到达 broker，装上 reporter 就会出现在板子上。

**前提**：broker 所在机器（当前为开发 PC `<broker-ip>:1884`）对服务器可达——
校园网内的服务器通常直接可达；校外服务器需要先把 broker 挂到公网并加认证（见下"生产化"）。

**服务器上执行**（Linux）：

```bash
# 1. 把 reporter/ 目录拷过去（scp / git clone 均可）
scp -r reporter/ user@gpu-01:~/agentmon-src/

# 2. 一键安装：拷贝到 ~/.agentmon、装 paho-mqtt、注册 systemd 服务
ssh user@gpu-01
cd ~/agentmon-src/reporter
chmod +x install.sh
./install.sh <broker-ip> 1884

# 3. 把 install.sh 打印的 hooks JSON 合并进 ~/.claude/settings.json
#    （就是 7 个事件各指向 ~/.agentmon/agentmon_send.py）
```

macOS 没有 systemd：用 `install.sh` 打印的 nohup 行启动，或自己写 launchd。

**验证**：

```bash
# 服务器上任意目录启动一个 claude 会话，然后在本机看
mosquitto_sub -h <broker-ip> -p 1884 -t 'agentmon/v1/#' -v
# 板子上应出现新卡片；systemd 服务日志：
systemctl --user status agentmon
```

**生产化（把 broker 暴露到公网前必须做）**：当前 `mosquitto_agentmon.conf` 是
`allow_anonymous true` 的开发配置。上公网前加 `password_file`（或 TLS 8883），
daemon 侧用 paho 的 `username_pw_set`，板子侧 `mqtt_client.setCredentials()`。

## 已知约束

- 打开串口必须释放 DTR/RTS，否则会把 ESP32-C5 踹进下载模式（`test/read_serial.py` 已处理）。
- Codex CLI / Gemini CLI 适配器尚未实现（当前只有 claude-code）。
- `.claude/` 在 .gitignore 中；开源发布时需提供 settings 模板。
- broker 生产化：密码认证 + TLS（WSS）+ 防火墙策略，见 `mosquitto_agentmon.conf` 注释。
