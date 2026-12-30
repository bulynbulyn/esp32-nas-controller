# ESP32-C3 NAS 电源与 FN Connect 控制器

用一块 ESP32-C3 SuperMini 控制局域网里的 NAS 开关机和 FN Connect：

- **开机**：发送 Wake-on-LAN 魔术包
- **关机**：通过 SSH 公钥登录 NAS，执行受限的关机命令；手动关机先进入 30 秒倒计时，可取消
- **FN Connect**：通过独立的受限 SSH 账号开启/关闭 FN Connect；NAS 关机时会先自动 WOL
- **MQTT 远程触发**：通过公网或自建 MQTT Broker 远程下发开机、关机、开启/关闭 FN Connect 指令，并回传状态
- **米家 / 小爱同学（可选）**：通过巴法云把 NAS 开关机、FN Connect 变成米家开关，支持小爱语音控制
- **定时任务**：按星期和时间自动开关机，规则保存在 NVS，重启/OTA 不丢
- **临时调整与下次动作预告**：不改已保存的日程，临时跳过下一次关机、保持开机 1/4/8 小时或暂停日程；首页显示下次动作和倒计时
- **局域网 Web 管理页**：状态、电源/FN Connect 滑动开关、临时调整、定时任务、OTA、事件记录（中文日志），显示 MQTT 与巴法云连接状态
- **mDNS**：可通过 `http://fnos-nas-ctl.local/` 访问管理页
- **HTTP API**：供脚本或其他系统调用

![网页管理界面](docs/screenshot.png)

> 本 README 由 AI 生成，请结合项目实际情况核对。

> 这是一个局域网自用工具，不是面向公网的服务。部署前请阅读文末的安全说明。

## 硬件需求

- ESP32-C3 SuperMini（或兼容的 ESP32-C3 开发板）
- USB 数据线，用于首次烧录和查看串口日志
- 5V 常供电的 USB 电源（建议接充电头或路由器 USB 口，不要插在 NAS 自己的 USB 口上）
- 2.4 GHz Wi-Fi（ESP32-C3 不支持 5 GHz）
- NAS 已开启 SSH 和 Wake-on-LAN，并有一个可创建受限账号的管理员权限
- 可选：板上 GPIO8 状态 LED（多数 SuperMini 为低电平点亮，可在 `app_config.h` 里调整）

## 仓库结构

```text
.
├── README.md
├── AGENTS.md
├── LICENSE
├── nas-setup-espctl.sh          # 在 NAS 上创建受限关机账号的脚本
├── docs/
│   └── screenshot.png           # 网页界面截图
├── firmware/
│   ├── CMakeLists.txt
│   ├── partitions.csv           # NVS + 双 OTA 分区表
│   ├── sdkconfig.defaults
│   └── main/
│       ├── app_config.h         # 通用默认配置（可被 secrets.h 覆盖）
│       ├── secrets.example.h    # 本地配置模板，复制成 secrets.h 后填写
│       ├── main.c / nas_ctl.c / mqtt_bridge.c / bemfa_bridge.c / web_server.c / ...
│       └── web_page.html        # 内嵌的网页界面
└── setup/
    ├── build-firmware.sh
    ├── flash-firmware.sh
    ├── hostkeys-to-c.py         # 由 ssh-keyscan 输出生成主机密钥数组
    ├── serial-log.py
    └── usb-jtag-boot.py
```

## 首次配置

### 1. 环境准备

需要：

- [ESP-IDF](https://docs.espressif.com/projects/esp-idf/en/latest/esp32c3/get-started/) **v5.5.x**（本项目在 v5.5.7 下验证）
- Git、OpenSSH 客户端、OpenSSL
- Python 3（ESP-IDF 自带环境；`setup/` 里的串口脚本额外需要 `pyserial`）

配置 ESP-IDF 环境（路径按你的安装位置调整）：

```bash
# Linux / macOS / WSL
. "$HOME/esp/esp-idf/export.sh"
```

第一次构建时，ESP-IDF 组件管理器会自动下载 `skuodi/libssh2_esp` 和 `espressif/mdns`，需要网络连接。

### 2. 准备 ESP32 → NAS 的 SSH 密钥

固件会把一对 SSH 密钥嵌入固件中，用来登录 NAS。在仓库根目录执行：

```bash
cd firmware/main
ssh-keygen -t rsa -b 2048 -m PEM -N "" -C "esp32-c3-nas-ctl" -f esp32_nas_rsa
cd ../..
```

生成两个文件：

- `firmware/main/esp32_nas_rsa`（私钥）
- `firmware/main/esp32_nas_rsa.pub`（公钥）

这两个文件已被 `.gitignore` 忽略。**私钥不能提交、不能发布**；固件会把它嵌入 Flash，所以拿到固件或设备的人也能使用它，请妥善保管烧录产物。

### 3. 创建本地配置 `secrets.h`

```bash
cp firmware/main/secrets.example.h firmware/main/secrets.h
```

编辑 `firmware/main/secrets.h`，把占位值换成你自己的配置：

```c
/* Wi-Fi */
#define WIFI_SSID "你的2.4GWiFi名称"
#define WIFI_PASSWORD "你的WiFi密码"

/* Web / API 访问令牌：建议用随机长字符串 */
#define WEB_TOKEN "用 openssl rand -hex 24 生成的随机值"

/* NAS 连接信息 */
#define NAS_IP_ADDR "192.168.1.100"       /* NAS 的局域网 IP */
#define NAS_SSH_PORT 22                    /* NAS 的 SSH 端口 */
#define NAS_SSH_USER "espctl"              /* NAS 上的受限关机账号 */
#define NAS_FN_SSH_USER "espfn"            /* NAS 上的受限 FN Connect 账号 */
#define NAS_MAC_BYTES { 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF } /* NAS 网卡 MAC */
#define NAS_SUBNET_BROADCAST "192.168.1.255" /* 所在网段的广播地址 */
```

- 生成访问令牌：`openssl rand -hex 24`
- MAC 转换示例：`AA:BB:CC:DD:EE:FF` → `{ 0xAA, 0xBB, 0xCC, 0xDD, 0xEE, 0xFF }`
- 不知道 MAC 时，在 NAS 上运行 `ip link` 查看有线网卡地址
- `NAS_IP_ADDR` 等值在 `secrets.h` 中定义后会覆盖 `app_config.h` 的占位默认值

可选：在 `secrets.h` 中追加以下配置即可启用 MQTT 远程触发：

```c
#define MQTT_BROKER_URI "mqtts://broker.example.com:8883"
#define MQTT_USERNAME "broker-user"
#define MQTT_PASSWORD "broker-password"
#define MQTT_TOPIC_PREFIX "fnos-nas-ctl/your-unique-suffix"
#define MQTT_CMD_TOKEN "用 openssl rand -hex 24 生成的随机值"
```

- 不定义 `MQTT_BROKER_URI` 时固件不会连接 MQTT，其余功能不受影响
- 生产环境请使用 `mqtts://`（TLS），并设置非空的 `MQTT_CMD_TOKEN`；每条指令都必须携带该令牌
- `MQTT_TOPIC_PREFIX` 建议包含随机后缀，避免使用常见的默认主题

#### 配置 NAS 主机密钥指纹

固件会校验 NAS 的 SSH 主机密钥，防止连到冒充的 NAS。在仓库根目录执行：

```bash
ssh-keyscan -p <NAS_SSH_PORT> <NAS_IP_ADDR> > /tmp/nas-hostkeys.txt
python3 setup/hostkeys-to-c.py /tmp/nas-hostkeys.txt >> firmware/main/secrets.h
```

`hostkeys-to-c.py` 会输出 `NAS_HOSTKEY_SHA256_ED25519`、`NAS_HOSTKEY_SHA256_ECDSA`、`NAS_HOSTKEY_SHA256_RSA` 中的可用项，直接追加到 `secrets.h` 即可。NAS 只提供部分密钥类型时，其余类型保持默认的无效值，不影响已填写的类型。

如果重复生成过主机密钥数组，先删除 `secrets.h` 中旧的 `NAS_HOSTKEY_*` 定义再追加，避免重复宏。`/tmp/nas-hostkeys.txt` 只用于本地生成，不要提交到仓库。

### 4. 在 NAS 上创建受限账号（关机 + FN Connect）

把脚本和刚才生成的公钥传到 NAS：

```bash
scp -P <NAS_SSH_PORT> nas-setup-espctl.sh firmware/main/esp32_nas_rsa.pub <管理者账号>@<NAS_IP_ADDR>:/tmp/
ssh -p <NAS_SSH_PORT> -t <管理者账号>@<NAS_IP_ADDR> \
  'sudo bash /tmp/nas-setup-espctl.sh /tmp/esp32_nas_rsa.pub --test'
```

脚本会：

- 创建本地用户 `espctl`（或通过 `NAS_USER=...` 指定）：锁定密码登录，只允许 `poweroff`
- 创建本地用户 `espfn`（或通过 `NAS_FN_USER=...` 指定）：锁定密码登录，只能通过受限脚本执行
  `fnconnect-on`、`fnconnect-off`、`fnconnect-status`
- 把公钥写入两个用户的 `/home/<用户>/.ssh/authorized_keys`，加上 `restrict` 和强制命令限制
- 安装 `/usr/local/sbin/espfn-dispatch`、`/usr/local/sbin/espfn-ctl`，并写入对应的 sudoers 白名单
- FN Connect 的开关状态保存在本地 PostgreSQL 数据库 `trim_connect` 的 `system` 表里
  （`key='trim_connect'`，值为 `open`/`closed`）；帮助脚本会更新该字段并重启常驻的
  `trim_connect.service`
- `--test` 模式下两个账号登录都只执行 `/bin/echo ssh-ok`

先用 `--test` 验证两个账号的公钥登录：

```bash
ssh -T -p <NAS_SSH_PORT> -i firmware/main/esp32_nas_rsa \
  -o IdentitiesOnly=yes -o BatchMode=yes espctl@<NAS_IP_ADDR>
ssh -T -p <NAS_SSH_PORT> -i firmware/main/esp32_nas_rsa \
  -o IdentitiesOnly=yes -o BatchMode=yes espfn@<NAS_IP_ADDR>
```

两条都输出 `ssh-ok` 就说明成功了。然后重新执行 **不带 `--test`** 的脚本命令，切换为真正的权限：

```bash
ssh -p <NAS_SSH_PORT> -t <管理者账号>@<NAS_IP_ADDR> \
  'sudo bash /tmp/nas-setup-espctl.sh /tmp/esp32_nas_rsa.pub'
```

> 切到正式模式后，用这个密钥登录会直接触发 NAS 关机，不要再把上面的 `ssh -T ...` 命令当作无影响的测试来执行。

> 正式模式下 `espfn` 不带命令登录只会输出 FN Connect 状态，不会开关服务。`trim_connect.service`
> 是一直运行的，`systemctl start/stop` 并不等于 FN Connect 开关；脚本通过 `trim_connect` 数据库字段控制，
> 再重启服务让远程隧道读取新状态。systemd 单元名会随 fnOS 版本变化，脚本会自动探测 `fn-connect`、
> `trim_connect` 等常见名称；如未找到，可在 NAS 的 `/etc/espfn-ctl.conf` 中显式设置 `FNCONNECT_UNIT=...`。
> 数据库字段属于 fnOS 内部实现，升级系统后请先用 `fnconnect-status` 验证；表结构变化时脚本会报错，
> 也可在 `/etc/espfn-ctl.conf` 中调整 `FNCONNECT_DB`/`FNCONNECT_KEY`。

> 从旧版本升级时，重新执行一次不带 `--test` 的脚本即可补建 `espfn` 账号和 FN Connect 帮助脚本；
> `espctl` 的关机行为保持不变。

如果 NAS 的关机命令路径不是 `poweroff`，或系统没有 `sudo`/`ssh-keyscan` 的特殊行为，请按实际情况调整脚本和配置。

### 5. 编译与烧录

```bash
cd firmware
idf.py set-target esp32c3
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

- `/dev/ttyACM0` 替换为你的串口设备；Windows 下通常是 `COMx`
- 串口日志走 ESP32-C3 的 USB Serial/JTAG，波特率设置不生效
- 首次烧录会写入双 OTA 分区表。若板子之前运行的是旧版单分区布局，先执行一次 `idf.py -p <PORT> erase-flash` 再烧录（会清空 NVS 和旧规则）
- 仓库默认不启用 Flash 加密和 NVS 加密，本地开发/自用不会烧写 eFuse；因此 `secrets.h` 中的 Wi-Fi 密码、Web Token 和固件内嵌的 SSH 私钥会以明文保存在 Flash 中。需要加密时按下方“启用 Flash 加密（可选）”配置
- 也可以使用辅助脚本：`setup/build-firmware.sh`、`setup/flash-firmware.sh`，脚本默认使用 `$IDF_PATH` 或 `$HOME/esp/esp-idf`

如果烧录后串口只输出 `waiting for download`，短按板子上的 **RESET/EN** 键或重新插拔 USB。

### 6. 首次启动与访问

1. 设备连接到配置的 2.4 GHz Wi-Fi，DHCP 主机名为 `fnos-nas-ctl`
2. 在路由器设备列表里找到 ESP32 的 IP，或从串口日志中查找 `网页服务已就绪：http://.../`
3. 浏览器打开 `http://<ESP32_IP>/`，或支持 mDNS 的设备上直接打开 `http://fnos-nas-ctl.local/`
4. 首次打开会要求输入 **访问令牌**，即 `secrets.h` 里的 `WEB_TOKEN`（仅保存在当前浏览器 `localStorage`）
5. 建议在路由器里给 ESP32 设置 DHCP 固定 IP，方便长期访问

页面可以查看 NAS 状态，通过滑动开关控制开关机和 FN Connect，设置临时调整、编辑定时任务、上传固件 OTA，以及查看最近事件记录；顶部显示 MQTT 与巴法云连接状态。

## 启用 Flash 加密（可选）

仓库默认关闭 Flash 加密，以免首次启动烧写 eFuse。如果准备在设备端加密 Flash，请在确认后按以下步骤开启（eFuse 写入不可逆）：

1. 在 `firmware/sdkconfig.defaults` 中添加：

   ```c
   CONFIG_SECURE_FLASH_ENC_ENABLED=y
   ```

   ESP-IDF 会同时启用 NVS 加密；`firmware/partitions.csv` 已预留 `nvs_keys` 分区。
2. 删除本地已有的 `firmware/sdkconfig`（或使用新的 build 目录），重新执行 `idf.py set-target esp32c3` 让配置重新生成。
3. 先执行 `idf.py -p <PORT> erase-flash`，再执行 `idf.py -p <PORT> flash`。首次启动会烧写 eFuse 并原地加密 Flash，请保持供电；原 NVS 中的定时规则和临时设置会被清空。
4. 完成首次加密后，USB 升级需改用 `idf.py -p <PORT> encrypted-flash`（只更新应用可用 `encrypted-app-flash`）；网页 OTA 不受影响。
5. 该配置为 Development 模式，未启用 Secure Boot；不要把它当成防止物理刷写的完整安全方案。

## 后续升级（OTA）

首次 USB 烧录之后，后续更新不需要再插线：

1. 重新执行 `idf.py build`（或 `setup/build-firmware.sh`）
2. 打开网页的“固件升级”，上传 `firmware/build/fnos_nas_ctl.bin`
3. 升级完成后设备自动重启，刷新页面即可

OTA 使用非活动分区写入，升级不会丢失 NVS 中的定时规则。新固件启动后需要正常连接 Wi-Fi 并对时成功才会被标记为有效，否则重启时会回滚到旧固件。

## HTTP API

所有 `/api/*` 请求都需要请求头：

```text
X-Auth-Token: <WEB_TOKEN>
```

| 方法 | 路径 | 说明 |
|---|---|---|
| GET | `/api/status` | 设备状态、NAS 状态、MQTT/巴法云连接状态、主机时间、空闲堆、构建信息、下次动作、临时调整状态、最近事件 |
| GET | `/api/schedule` | 读取定时规则 |
| POST | `/api/schedule` | 保存新规则（从下一个规则触发时刻生效） |
| POST | `/api/power` | 手动开机/关机，body 为 `{"action":"on"}`、`{"action":"off"}` 或 `{"action":"cancel_off"}` |
| POST | `/api/fnconnect` | 开启/关闭 FN Connect，body 为 `{"action":"on"}` 或 `{"action":"off"}` |
| POST | `/api/override` | 设置/取消临时调整，见下方说明 |
| POST | `/api/ota` | OTA 上传，body 为固件 `.bin` 原始二进制 |
| POST | `/api/reboot` | 重启 ESP32 |

规则 JSON 中 `days` 是位图：bit0=周日、bit1=周一……bit6=周六，`127` 表示每天。

设备状态中的 `mqtt_enabled`/`mqtt_connected` 和 `bemfa_enabled`/`bemfa_connected` 分别表示对应的远程桥是否已配置和是否已连接。

```json
{
  "rules": [
    {"days": 127, "hour": 8, "minute": 30, "action": "on"},
    {"days": 100, "hour": 23, "minute": 0, "action": "off"}
  ]
}
```

示例：

```bash
curl -H 'X-Auth-Token: <WEB_TOKEN>' http://<ESP32_IP>/api/status

curl -X POST http://<ESP32_IP>/api/power \
  -H 'Content-Type: application/json' \
  -H 'X-Auth-Token: <WEB_TOKEN>' \
  -d '{"action":"on"}'
```

手动 `off` 会先进入 30 秒倒计时（`/api/status` 中 `manual_off_pending=true`、`manual_off_remaining_s` 为剩余秒数），期间发送 `{"action":"cancel_off"}` 可以取消；定时任务触发的关机不受倒计时影响。

## 临时调整与下次动作预告

首页的“下次动作”按已保存的规则计算下一次开关机并显示倒计时；若有临时调整，会提示“将跳过”或“保持开机中，本次不执行”，日程暂停时显示“日程已暂停”。

“临时调整”卡片中的设置保存在 NVS，重启/OTA 后仍有效：

- **跳过下次关机**：只跳过一次下一次定时关机，用后自动清除。例如每天 23:00 关机，22:00 设置后，当天 23:00 不关机，之后按原规则执行。
- **保持开机 1 / 4 / 8 小时**：期间不执行定时关机，但不会主动开机；到期后按当前日程重新校准，如果当时日程期望关机，会立即执行关机。期间可以重新选择时长或点“取消保持”。
- **暂停 / 恢复日程**：暂停期间不执行自动开关机，手动操作和 MQTT 指令仍然有效；恢复后立即按当前日程校准。
- 当前有动作正在执行时不能修改（API 返回 409）。

`POST /api/override` 的 body 支持：

| action | 参数 | 说明 |
|---|---|---|
| `skip_next_off` / `clear_skip_next_off` | — | 设置/取消跳过下一次定时关机 |
| `hold_on` | `hours`: 1–168 | 保持开机指定小时数（只阻止定时关机，不会主动开机） |
| `clear_hold_on` | — | 取消保持开机 |
| `pause` / `resume` | — | 暂停/恢复自动日程 |

```bash
curl -X POST http://<ESP32_IP>/api/override \
  -H 'Content-Type: application/json' \
  -H 'X-Auth-Token: <WEB_TOKEN>' \
  -d '{"action":"hold_on","hours":4}'
```

`/api/status` 新增 `overrides` 和 `next_action` 字段。`next_action` 包含 `action`、`at`、`in_seconds`、`time`；`overrides` 包含 `schedule_paused`、`skip_next_off`、`hold_on_active`、`hold_on_remaining_s`、`hold_on_until`。

## MQTT 远程触发（可选）

在 `secrets.h` 中配置 `MQTT_BROKER_URI` 等参数后，设备联网会自动连接 Broker 并订阅命令主题：

| 主题 | 方向 | 说明 |
|---|---|---|
| `<prefix>/cmd` | 订阅 | 接收远程指令 |
| `<prefix>/status` | 发布（retained） | 设备/NAS 状态；连接、状态变化时以及每 30 秒更新 |
| `<prefix>/result` | 发布 | 指令受理结果 |

其中 `<prefix>` 是 `MQTT_TOPIC_PREFIX`。指令 payload 推荐使用 JSON：

```json
{"token": "<MQTT_CMD_TOKEN>", "action": "fnconnect_on"}
```

也支持纯文本 `fnconnect_on <MQTT_CMD_TOKEN>`。保留（retained）的指令会被忽略，避免设备重连后重复执行。

| action | 说明 |
|---|---|
| `on` | 开机（WOL） |
| `off` | 手动关机（先进入 30 秒倒计时） |
| `cancel_off` | 取消尚未执行的关机倒计时 |
| `fnconnect_on` | 开启 FN Connect；NAS 离线时先 WOL，再通过 `espfn` 账号执行 |
| `fnconnect_off` | 关闭 FN Connect |
| `skip_next_off` / `clear_skip_next_off` | 设置/取消跳过下一次定时关机 |
| `hold_on` | 保持开机（只阻止定时关机）；JSON 需带 `"hours": 1..168`，纯文本写成 `hold_on:4 <token>` |
| `clear_hold_on` | 取消保持开机 |
| `pause` / `resume` | 暂停/恢复自动日程 |
| `status` | 立即发布一次状态 |

`power_on` / `nas_on`、`power_off` / `nas_off`、`fnconnect` / `fn_on`、`fn_off` 也可作为别名。

示例（以 `mosquitto_pub`/`mosquitto_sub` 为例）：

```bash
mosquitto_sub -h broker.example.com -p 8883 --cafile /etc/ssl/certs/ca-certificates.crt \
  -t 'fnos-nas-ctl/<suffix>/status' -v

mosquitto_pub -h broker.example.com -p 8883 --cafile /etc/ssl/certs/ca-certificates.crt \
  -t 'fnos-nas-ctl/<suffix>/cmd' \
  -m '{"token":"<MQTT_CMD_TOKEN>","action":"fnconnect_on"}'
```

`<prefix>/result` 返回的受理结果示例：

```json
{"ok": true, "action": "fnconnect_on", "message": "queued"}
```

`<prefix>/status` 包含 `bridge`、`nas_online`、`desired`、`action`、`manual_off_pending`、`manual_off_remaining_s`、`wifi_connected`、`time_valid`、`time`、`uptime_s`、`fw_version`、`overrides`、`next_action`、`last_event_time`、`last_event` 等字段；动作是异步执行的，可结合 `action` 和 `last_event` 判断 FN Connect 开启成功、失败或超时。设备掉线时，Broker 会把状态主题更新为 `{"bridge":"offline"}`。

> 如临时使用公共测试 Broker（例如 `mqtts://broker.emqx.io:8883`），请配合随机主题前缀和随机指令令牌，仅用于快速验证；长期使用建议换成自建或受 ACL 保护的 Broker。

## 米家 / 小爱同学接入（可选，巴法云）

固件可以通过 [巴法云](https://cloud.bemfa.com/) 接入米家 App 和小爱同学。ESP32 与巴法云的
**MQTT 设备云**保持长连接，巴法云再把主题同步为米家开关；固件不直接连接米家云端。该功能默认关闭，
不配置时不影响其他功能。

### 1. 在巴法云创建主题

1. 注册并登录巴法云，在控制台获取 **私钥（UID）**。
2. 进入 **MQTT 设备云**（不是 TCP 设备云），创建主题：
   - 主题名只使用字母、数字或下划线，以 `006` 结尾，例如 `nas_power006`、`nas_fn006`；
   - 主题类型选 **MQTT**，消息格式选 **字符串**（不要用 JSON 主题）；
   - 记下主题本身（不是昵称）；小爱里使用的设备名由“昵称”决定，例如“NAS 电源”。
3. 在米家 App 绑定巴法云：米家 App → 我的 → 其他平台设备 → 添加 → 巴法 → 输入巴法云账号。
   绑定后以 `006` 结尾的主题会自动同步成开关。

> 本固件使用的是巴法云的 MQTT 设备云；在 TCP 设备云创建的主题不能用于这里。

### 2. 配置固件

在 `firmware/main/secrets.h` 中追加（没有配置的项保持注释即可）：

```c
#define BEMFA_UID "你的巴法云私钥(UID)"
#define BEMFA_TOPIC_POWER "nas_power006"   /* NAS 开关机 */
#define BEMFA_TOPIC_FN "nas_fn006"         /* 可选：FN Connect 开关 */
```

- 至少配置 `BEMFA_TOPIC_POWER`、`BEMFA_TOPIC_FN` 之一；两个都配置时必须不同。
- `BEMFA_UID` 必须非空。主题名长度 4–64，只能包含字母、数字、下划线，且必须以 `006` 结尾；
  配置不合法时串口会输出 `bemfa` 错误日志，该功能保持关闭，其他功能不受影响。
- 默认使用 TLS 连接 `bemfa.com:9503` 并校验证书。如果所在网络无法访问 9503，可在 `secrets.h`
  中临时加 `#define BEMFA_USE_TLS 0` 改用 9501 明文端口，但不推荐。
- 重新编译并烧录，或通过网页 OTA 升级。启动后串口会输出 `bemfa: bridge started ...`；
  `/api/status` 中也可以查看 `bemfa_enabled`、`bemfa_connected`。

### 3. 使用

- 对小爱说“**打开 NAS 电源**”/“**关闭 NAS 电源**”，或在米家 App 里操作同名开关。
  - 开：发起 WOL 开机；关：发起手动关机（30 秒倒计时，可像网页操作一样取消）。
  - 指令与网页/API/MQTT 共用动作状态机，已有动作在执行时新指令会被忽略并记入事件记录。
- 配置了 `BEMFA_TOPIC_FN` 后，还可以用 FN Connect 开关（如“打开 NAS FN Connect”）。
  `on` 会开启 FN Connect（NAS 离线时先唤醒），`off` 会关闭 FN Connect。
- 电源开关的真实通断状态会通过 `<topic>/up` 回写到巴法云。NAS 开机过程中最多 3 分钟内不回写
  “离线”，避免米家开关在启动期间来回弹；超过 3 分钟仍离线则回写 `off`。
- FN Connect 主题只接收开关指令，固件目前没有可靠的服务状态来源，因此不主动回写该主题状态。

> 米家把巴法云作为“其他平台设备”接入：设备只显示在「我的 → 其他平台设备 → 巴法」的同步列表，不会出现在米家首页，也不支持设置家庭和房间，但可以通过小爱同学控制。在巴法云修改昵称后，需要在米家点一次“同步设备”才会更新。

## 行为说明

- 状态检测：TCP 连接 NAS 的 SSH 端口，连续 2 次失败后判定离线
- 开机：向 `NAS_SUBNET_BROADCAST:9` 和 `255.255.255.255:9` 发送 WOL 魔术包，每 60 秒重试；10 分钟未上线则放弃
- 关机：SSH 公钥认证后执行 NAS 上的受限命令；5 分钟未离线则重试，不会强制断电
- FN Connect：NAS 离线时先按开机流程 WOL，上线后通过 `espfn` 账号执行 `fnconnect-on/off`；SSH 失败每 60 秒重试，5 分钟未成功则超时
- MQTT：断线自动重连；指令必须携带 `MQTT_CMD_TOKEN` 且不会执行 retained 指令；状态主题 retained 发布，指令受理结果发布到 `result`
- 巴法云：MQTT over TLS 长连接，断线自动重连；收到 `on`/`off` 后复用动作状态机；只订阅配置的 `006` 主题，
  忽略 retained 指令；NAS 开关状态变化通过 `<topic>/up` 回写，开机宽限期为 3 分钟
- 内存：同时启用公共 MQTT 与巴法云时有两个 TLS 客户端；libssh2 的 SSH 会话约需 80KB 连续堆内存。默认配置已降低 TLS 收发缓冲和 Wi-Fi 动态缓冲数量，修改这些选项后需验证 SSH 命令仍能执行
- 临时调整：不改动已保存的日程；跳过下次关机只生效一次；保持开机期间跳过定时关机，到期后按日程校准；暂停期间跳过自动日程，恢复后立即校准；状态保存在 NVS
- 手动关机（网页/API/MQTT 的 `off`）先倒计时 30 秒（`NAS_MANUAL_OFF_DELAY_MS` 可调），期间可通过网页或 `cancel_off` 取消；定时任务关机立即执行
- 手动操作不修改时间表；下一次规则触发后会重新按时间表校准
- 保存时间表后，新规则从下一个规则时刻开始执行，不会立即改变 NAS 状态
- 上电联网并对时成功后，会按当前规则校准一次 NAS 状态
- NTP 默认 `ntp.aliyun.com`、`ntp.tencent.com`、`pool.ntp.org`，时区 `CST-8`，可在 `app_config.h` 修改
- 状态 LED：闪烁 = 未联网/未对时/动作执行中；常亮 = NAS 在线；熄灭 = NAS 离线
- 默认时间表、时区、LED 引脚等通用配置在 [firmware/main/app_config.h](firmware/main/app_config.h)

## 安全说明

- **不要提交** `firmware/main/secrets.h`、`firmware/main/esp32_nas_rsa*`、`hostkeys.txt` 或任何包含真实 IP/MAC/令牌的文件；仓库 `.gitignore` 已覆盖它们
- 仓库通过 `.gitignore` 排除了本地配置、私钥、主机密钥、个人笔记和构建产物；发布或分享时请使用 `git push`，不要直接打包上传整个本地目录
- 仓库默认关闭 Flash Encryption 和 NVS 加密（不会烧写 eFuse）：Wi-Fi 密码、Web 访问令牌、SSH 私钥和 NVS 数据在 Flash 中以明文保存，拿到设备或固件即可读取。如需设备端加密，可按“启用 Flash 加密（可选）”开启；该模式为 Development 且未启用 Secure Boot，不能防止物理刷写/篡改
- `secrets.h` 中的 Wi-Fi 密码、Web 访问令牌会编译进固件，SSH 私钥也内嵌在镜像中；构建产物 `.bin`、`build/` 目录和串口日志仍是明文，请妥善保管，不要分享或提交
- Web/API 是局域网内的明文 HTTP，没有 HTTPS；不要直接做端口映射暴露到公网。需要外网访问时请走 VPN
- `WEB_TOKEN` 是唯一访问控制，请使用足够长的随机值；泄露后更换并重新编译/OTA
- 建议给 ESP32 在路由器中固定 IP，并通过防火墙限制只有你能访问它
- 若不小心把凭据提交到 Git，立即更换 Wi-Fi 密码、Web Token 和 SSH 密钥，并清理 Git 历史
- 在 NAS 上只开放受限账号（`espctl` 关机、`espfn` 控制 FN Connect），不要把管理员账号或 shell 权限交给 ESP32
- 飞牛 FN Connect 开关目前依赖本地 PostgreSQL 的 `trim_connect` 数据库字段，属于非公开实现；升级 fnOS 后先验证 `fnconnect-status` 和实际开关效果，必要时更新帮助脚本
- MQTT 凭证、主题前缀和 `MQTT_CMD_TOKEN` 会编译进固件；务必使用 `mqtts://`，为 Broker 启用认证/ACL，限制只有你的设备能发布 `<prefix>/cmd`。公共 Broker 上不要使用容易猜到的主题或令牌，泄露后立即更换并重新编译/OTA
- 巴法云 `BEMFA_UID` 相当于该平台的私钥，`BEMFA_TOPIC_*` 决定谁能向对应主题下发指令；它们都会编译进固件，不要提交、分享或回显。该桥接默认启用 TLS，但数据仍会经过第三方云服务，请按需要决定是否启用
- FN Connect 开启后 NAS 会暴露远程访问入口，不需要时及时关闭

## 常见问题

- **开机后网页打不开**：确认设备已连接 2.4 GHz Wi-Fi；用串口日志或路由器客户端列表查看设备 IP
- **`.local` 地址打不开**：确认系统支持 mDNS（Windows/Android/iOS/macOS 通常支持，部分 Windows 环境需要 Bonjour）；也可直接用 IP 访问
- **SSH 主机密钥校验失败**：重新执行 `ssh-keyscan` 和 `setup/hostkeys-to-c.py`，更新 `secrets.h` 中对应的 `NAS_HOSTKEY_SHA256_*`
- **公钥认证失败**：确认 `firmware/main/esp32_nas_rsa.pub` 已写入 NAS 的 `authorized_keys`，且 `secrets.h` 的 `NAS_SSH_USER` 与 NAS 用户一致
- **FN Connect 操作失败**：确认已用新版 `nas-setup-espctl.sh` 创建 `espfn` 账号并完成正式模式安装；用 `espfn` 登录查看 `fnconnect-status` 的状态值。飞牛开关存在 `trim_connect` 库的 `system` 表，`systemctl` 不能开关 FN Connect；升级 fnOS 后如字段或服务名变化，检查 `systemctl list-unit-files | grep -iE 'fn|trim'` 与数据库结构，必要时在 `/etc/espfn-ctl.conf` 设置 `FNCONNECT_UNIT`、`FNCONNECT_DB` 或 `FNCONNECT_KEY`
- **MQTT 连不上 Broker**：检查 `MQTT_BROKER_URI`、用户名/密码、`mqtts://` 端口和 DNS；公共 Broker 需要设备能访问公网 8883 端口
- **MQTT 指令没有执行**：确认发布到了 `<prefix>/cmd`，payload 中 `token` 与 `MQTT_CMD_TOKEN` 一致，并查看 `<prefix>/result` 和事件记录；设备正在执行其他动作时会拒绝新指令
- **米家里看不到巴法云设备**：确认主题创建在巴法云 **MQTT 设备云**，协议选 MQTT、消息格式选字符串，主题名以 `006` 结尾；确认已把巴法云账号绑定到米家“其他平台设备”，并在主题设置里填了昵称
- **巴法云连不上**：查看串口 `bemfa` 日志；检查 `BEMFA_UID` 和主题名是否正确、路由器和 DNS 能否访问 `bemfa.com:9503`；如果 9503 被拦截，可临时用 `BEMFA_USE_TLS 0` 测试 9501；`/api/status` 中 `bemfa_enabled` 为 `true`、`bemfa_connected` 为 `false` 表示已配置但尚未连接
- **小爱指令没反应**：确认说的是主题昵称；查看事件记录是否有“收到巴法云指令”或“巴法云指令被忽略”；如果 NAS 正在执行开机/关机/FN Connect 动作，新指令会被忽略。FN Connect 主题只接收 `on`/`off`，且不回写状态
- **WOL 不生效**：确认 NAS MAC 正确、已开启 Wake-on-LAN，并检查路由器是否阻止广播；可优先使用 NAS 所在网段的广播地址
- **串口没有输出**：确认使用的是支持数据的 USB 线，并检查设备是否进入了下载模式；短按 RESET/EN 后重试
- **OTA 失败**：确认上传的是 `fnos_nas_ctl.bin` 而不是整个压缩包或目录；升级期间保持供电

## 相关文件

- [firmware/main/app_config.h](firmware/main/app_config.h)：通用默认配置
- [firmware/main/secrets.example.h](firmware/main/secrets.example.h)：本地配置模板
- [firmware/main/web_page.html](firmware/main/web_page.html)：网页界面
- [firmware/main/web_server.c](firmware/main/web_server.c)：HTTP API 与 OTA
- [firmware/main/mqtt_bridge.c](firmware/main/mqtt_bridge.c)：MQTT 远程指令、状态和结果发布
- [firmware/main/bemfa_bridge.c](firmware/main/bemfa_bridge.c)：巴法云 / 米家 / 小爱桥接
- [firmware/main/nas_ctl.c](firmware/main/nas_ctl.c)：调度、WOL、SSH 和状态机
- [setup/hostkeys-to-c.py](setup/hostkeys-to-c.py)：主机密钥数组生成工具
- [nas-setup-espctl.sh](nas-setup-espctl.sh)：NAS 侧受限账号安装脚本

## 许可证

本项目采用 [MIT 许可证](LICENSE)。
