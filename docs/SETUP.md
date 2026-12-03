# 从零搭建桌面小屏（Windows）

本指南针对**微雪 ESP32-S3-Touch-LCD-1.54 触屏版**。依次完成软件安装、设备配置、Windows 服务、编译烧录。想先体验时钟和计时功能，可以暂时不启动 Windows 服务；Codex 额度页需要它。

## 1. 准备设备和软件

准备开发板、能传数据的 USB 线、一台 Windows 电脑和可用的 Wi-Fi。设备只支持 2.4 GHz Wi-Fi；可以使用 Windows 移动热点，也可以让电脑和设备连接同一局域网。电脑需允许设备访问 TCP 8766 端口。安装 [Arduino IDE](https://www.arduino.cc/en/software) 和 [Python 3](https://www.python.org/downloads/windows/)，安装 Python 时勾选“Add python.exe to PATH”。

在 Arduino IDE 的“文件 → 首选项 → 其他开发板管理器地址”加入 Espressif 稳定版地址：

```text
https://espressif.github.io/arduino-esp32/package_esp32_index.json
```

然后在“工具 → 开发板 → 开发板管理器”搜索 `esp32`，安装 **esp32 by Espressif Systems 3.2.0**。如果访问慢，Espressif [安装说明](https://docs.espressif.com/projects/arduino-esp32/en/latest/installing.html)提供中国镜像地址。

在 Arduino IDE 的“工具 → 管理库”安装以下版本。通过库管理器安装的方法见 [Arduino 官方说明](https://support.arduino.cc/hc/en-us/articles/5145457742236-Install-libraries-in-the-Arduino-IDE)。

| 库 | 本项目已使用的版本 |
| --- | --- |
| LVGL | 8.3.11，**不要直接用 9.x** |
| GFX Library for Arduino | 1.6.0 |
| SensorLib | 0.2.6 |
| ArduinoJson | 7.3.0 |

这些是原项目最近编译环境中查到的版本。后续版本可能可用，但本指南以这组版本为起点。

## 2. 建立自己的设备配置

在 `firmware/codex-mini/` 中，把 `LocalConfig.example.h` **复制**一份并命名为 `LocalConfig.h`。只修改新文件，不要在示例文件里填写密码。用文本编辑器设置：

```cpp
static const char *WIFI_SSID = "你的2.4G网络名称";
static const char *WIFI_PASSWORD = "你的Wi-Fi密码";
static const char *DEVICE_TOKEN = "稍后生成的设备令牌";
static const char *API_STATE = "http://192.168.137.1:8766/api/state";
static const char *API_REFRESH = "http://192.168.137.1:8766/api/refresh";
```

如果用 Windows 移动热点，先打开热点，再在 PowerShell 运行 `ipconfig`，找到热点网卡的 IPv4 地址。示例 `192.168.137.1` 只是常见网关；实际地址不同，就把上面两条 URL 的主机地址和 Windows 服务的监听地址一起改成实际值。若使用普通家庭 Wi-Fi，应填写 Windows 电脑在该局域网中的 IPv4 地址，并确保设备可以访问它。不要填 `127.0.0.1`，那只指向设备自身。

## 3. 生成设备令牌并配置 Windows 服务

在 PowerShell 中进入 `server/codex-mini-demo/`，运行：

```powershell
python -c "import secrets; from pathlib import Path; Path('device-token.txt').write_text(secrets.token_hex(32) + chr(10), encoding='ascii')"
```

这会创建一行随机的 `device-token.txt`。**已有文件时会覆盖；要保留原令牌就不要重复运行。** 打开它，把唯一的一行完整复制到 `LocalConfig.h` 的 `DEVICE_TOKEN` 引号内。不要把令牌发给别人或上传到 GitHub。

`device-token.txt` **不会由后端自动生成**。`device_api.py` 启动时读取它，用它校验设备发来的 `X-Codex-Mini-Token` 请求头。文件缺失或为空时服务不能启动；两边不一致时接口返回 HTTP 401。它仅用于设备访问本地接口，不是 Codex 账号令牌。

若 Windows 的设备可访问 IPv4 地址不是 `192.168.137.1`，在启动服务的 PowerShell 窗口先设置：

```powershell
$env:DEVICE_API_HOST = "你的Windows局域网IPv4地址"
```

该设置只影响当前 PowerShell 窗口。重新开窗口时需要再设置一次。若双击 `.bat` 启动脚本且使用了非默认地址，请先在 PowerShell 中设置变量，再从**同一窗口**运行 `server/codex-mini-launcher/start-codex-mini.ps1`。

## 4. 启动服务并检查连接

如需显示 Codex 额度，先在 Windows 上安装并登录 Codex，确认 PowerShell 运行 `codex --version` 有输出。`quota.py` 通过本机 `codex app-server` 读取当前账号额度。即使这个命令不可用，其余设备页面仍可工作，但额度页会显示不可用或缓存状态。

使用 `server/codex-mini-launcher/start-codex-mini.bat` 启动两个 Python 服务；或者在 `server/codex-mini-demo/` 中打开**两个** PowerShell 窗口，分别执行：

```powershell
python server.py
python device_api.py
```

浏览器打开 `http://127.0.0.1:8765`，确认本地仪表盘可访问。`server.py` 只监听本机 8765 端口；`device_api.py` 在所配置的 Windows 地址上监听 8766 端口，供设备访问。两者都要运行，设备才能显示最新额度。若出现地址绑定错误，检查 `ipconfig` 的实际地址及端口是否已被占用；若设备连接失败，检查电脑和设备是否在同一网络，以及 Windows 防火墙的专用网络入站规则。

Windows 服务也可选用 SSH 密钥读取 Ubuntu 上的 Codex 会话状态。首次使用桌面小屏不需要启用它；需要时设置 `LINUX_SSH_TARGET`、`LINUX_SSH_KEY` 后再启动 `server.py`，详见源码 `linux_ssh.py`。

## 5. 编译和烧录

在 Arduino IDE 打开 `firmware/codex-mini/codex-mini.ino`。`LocalConfig.h`、`lv_conf.h` 和其他 `.h` 文件必须留在同一文件夹。菜单“工具”中选择：

| 选项 | 已使用的设置 |
| --- | --- |
| 开发板 | **ESP32S3 Dev Module** |
| Flash Size | **16MB** |
| PSRAM | **OPI PSRAM** |
| Partition Scheme | **3MB APP / 9MB FATFS（16MB）**，菜单显示文字可能略有不同 |
| USB CDC On Boot | **Enabled** |

这些选项来自原项目最近一次成功编译记录的 FQBN：`esp32:esp32:esp32s3:CDCOnBoot=cdc,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,PSRAM=opi`。连接 USB 数据线，在“工具 → 端口”选择设备串口；先点“验证/编译”，成功后点“上传”。上传完成后设备应进入时钟页。上传方式及驱动问题可参考[微雪设备文档](https://docs.waveshare.com/ESP32-S3-Touch-LCD-1.54)。

首次联网后设备会同步北京时间，并按 `WeatherConfig.h` 中的示例地点“北京”获取天气。要更换地点，修改其中的经纬度、时区和名称；如果改了中文地点名，还需在 Windows 上安装 Pillow（`python -m pip install Pillow`），运行 `python generate_weather_location.py` 更新地点文字资源，再重新编译。天气读取来自 Open-Meteo，不用填写天气 API 密钥。

## 6. 常见问题与换密钥

| 现象 | 先检查 |
| --- | --- |
| `LocalConfig.h: No such file or directory` | 是否从示例复制了文件，且与 `.ino` 同目录 |
| 找不到 `lvgl.h`、`Arduino_GFX_Library.h`、`TouchDrvCSTXXX.hpp` 或 `ArduinoJson.h` | 库是否安装，版本是否与上表一致；重启 Arduino IDE |
| 编译时报 LVGL 9 API 错误 | 改用 LVGL 8.3.11 |
| `device-token.txt` 缺失或空 | 按第 3 步生成，并在服务端目录启动 `device_api.py` |
| HTTP 401 / 额度同步失败 | 核对 `DEVICE_TOKEN` 与令牌文件完全一致；修改固件后重新烧录、修改文件后重启服务 |
| HTTP 502 | 设备接口已收到请求，但 8765 后端未正常运行 |
| Wi-Fi 连接失败 | SSID、密码、2.4 GHz 网络与热点状态 |
| 网页可用但设备离线 | 设备地址、`DEVICE_API_HOST`、TCP 8766 和防火墙 |
| 时间或天气不更新 | Wi-Fi 是否能访问互联网；NTP/天气服务是否可达 |

**轮换设备令牌：**停止 `device_api.py` → 重新运行第 3 步命令覆盖令牌文件 → 把新值写入 `LocalConfig.h` → 重新烧录设备 → 重启服务。旧令牌随服务重启失效。

**修改 Wi-Fi 密码：**先在热点或路由器中修改密码，再更新 `LocalConfig.h` 的 `WIFI_PASSWORD` 并重新烧录。Git 忽略 `LocalConfig.h` 和 `device-token.txt`；编译得到的固件二进制仍可能包含凭据，不要把含真实配置的 `.bin` 发布到公开仓库。设备接口使用普通 HTTP，共享令牌不提供传输加密，请只在可信局域网使用，不要把 8766 端口映射到公网。
