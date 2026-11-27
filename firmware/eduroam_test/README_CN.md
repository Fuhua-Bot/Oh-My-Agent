# T-Display-C5 eduroam 连接验证

AgentMon 通信层的前置验证：确认 ESP32-C5 可以通过 WPA2-Enterprise
（802.1X / PEAP-MSCHAPv2）接入 eduroam，并验证 DNS / TCP 数据通路可用。
本例程刻意保持最小 —— 不依赖 LVGL、按键或外部库，只用屏幕纯色反馈：

| 颜色 | 含义 |
| ---- | ---- |
| 蓝色 | 正在关联 / 正在 EAP 认证 |
| 绿色 | 已获取 IP，且 DNS + TCP 探测通过 |
| 红色 | 关联或认证失败（看串口 reason 码） |

## 配置

复制 `eduroam_test_config.h.example` 为同目录的 `eduroam_test_config.h`
（该文件已被 Git 忽略），填入学校提供的：

- `EDUROAM_TEST_EAP_METHOD`：`WPA2_AUTH_PEAP`（最常见）、`WPA2_AUTH_TTLS`
  或 `WPA2_AUTH_TLS`
- `EDUROAM_TEST_EAP_IDENTITY` / `USERNAME` / `PASSWORD`
- `EDUROAM_TEST_EAP_CA_CERT`：正式使用填学校 CA 的 PEM（`nullptr` 跳过校验，
  仅用于排查）

## 运行

PlatformIO 中选择 `eduroam_test` 环境（`platformio.ini` 中设置
`default_envs = eduroam_test`），Upload 后打开串口监视器（115200）。
诊断输出包括：

- 每次 Wi-Fi 事件的 reason 码（如 `AUTH_EXPIRE` = EAP 认证被拒，
  `NO_AP_FOUND` = SSID 不可见）
- 获取的 IP / 网关 / DNS
- DNS 解析与 TCP 连接探测（默认 `www.baidu.com:80`）及耗时
- 每 5 秒一行心跳状态（RSSI / 信道 / IP）
- 断线后每 15 秒自动重连

## 判读

串口出现 `>>> DATA PATH VERIFIED` 且屏幕为绿色，即 eduroam 链路完全可用；
若已拿到 IP 但探测失败，通常是校园网门户认证或防火墙拦截，而非 eduroam
本身的问题。
