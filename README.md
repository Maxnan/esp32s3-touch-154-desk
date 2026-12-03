# ESP32-S3 1.54 英寸桌面小屏

**适用设备：微雪 ESP32-S3-Touch-LCD-1.54（触屏版）。** 本项目把它做成桌面状态小屏：北京时间、天气、专注计时、喝水提醒，以及可选的 Codex 额度显示。普通的 `ESP32-S3-LCD-1.54` 非触屏版没有在本项目中验证。

> 首次使用请从 [安装、配置、编译和烧录指南](docs/SETUP.md) 开始。无需把作者的 Wi-Fi、密钥或电脑路径复制到自己的设备。

## 当前页面

| 页面 | 功能 |
| --- | --- |
| Codex 额度 | 读取 Windows 上已登录的 Codex 账号的 5 小时和每周剩余额度、重置时间；离线时显示缓存状态 |
| 时钟 | NTP 同步的北京时间、天气摘要、亮度和音量控制；右下角显示一个正在运行的专注或喝水小计时器 |
| 天气 | 今日、逐小时及 7 日预报；数据来自 Open-Meteo，地点可修改 |
| 专注 | 5、15、30、60 分钟计时，暂停、继续、重置和结束提示音 |
| 喝水 | 15、30、45、60 分钟间隔；每天 09:30–11:30 和 14:00–18:30 自动提醒，支持暂停、确认和延后 10 分钟 |

开机默认进入时钟页。BOOT 短按或左右滑动可切页；`+/KEY` 短按按当前页面分别执行额度刷新、亮度切换、天气刷新、专注暂停或喝水确认。在时钟页按住 `+/KEY` 约 0.8 秒切换全局静音。电源键短按熄屏或亮屏，长按约 2 秒关机。电量图标由电压估算，并非精确电量计。

## 项目结构

```text
firmware/codex-mini/         当前 Arduino 固件及界面资源
server/codex-mini-demo/      Windows 本地网页、Codex 额度后端、ESP32 接口
server/codex-mini-launcher/  Windows 双服务启动与停止脚本
docs/SETUP.md                面向首次使用者的安装和烧录步骤
```

设备的 Wi-Fi 和接口口令写入本机 `firmware/codex-mini/LocalConfig.h`；仓库只提供 `LocalConfig.example.h`。Windows 端共享口令写入 `server/codex-mini-demo/device-token.txt`。两份私密文件均被 Git 忽略，须由使用者自行创建。

运行额度页面需要 Windows 电脑与设备在同一个可互通的网络，且 Windows 上的 Codex 命令可用并已登录。时钟、天气、计时及提醒功能在固件中运行；天气和校时仍需要 Wi-Fi 联网。

本仓库只包含当前项目源码和生成的界面资源，不包含微雪完整示例包、历史备份和编译产物。微雪设备资料见[官方产品文档](https://docs.waveshare.com/ESP32-S3-Touch-LCD-1.54)。本项目由社区制作，与微雪和 OpenAI 无官方关联。

## 许可

本项目自有代码按 [MIT 许可证](LICENSE)发布。Arduino ESP32、LVGL、Arduino_GFX、SensorLib、ArduinoJson 等第三方组件应分别遵守其原有许可证；它们不随本仓库复制分发。
