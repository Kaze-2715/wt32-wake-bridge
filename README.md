# WT32 Wake Bridge

**从外网唤醒电脑，用一根网线管理开机卡。**

WT32 Wake Bridge 是一个基于 **WT32-ETH01** 的 Wake-on-LAN 开机卡。板子由独立的 5 V 电源供电，经 2.4 GHz Wi-Fi 接收外网指令，再从 RJ45 向电脑发送魔术包。打开浏览器就能远程开机，目标电脑关机时无需运行客户端。

同一个 RJ45 接口也是配置入口。电脑与开机卡直连后，可以在浏览器里扫描附近 Wi-Fi、添加网络、切换网络和删除记录。将开机卡带到新地点时，只要有网线和一台电脑，就能配置新网络。

![有线 Wi-Fi 配置页预览](docs/wifi-configuration.png)

*配置页预览，使用示例网络名称。*

```text
远程浏览器 ── HTTPS ── Nginx / Python 网关 ── MQTT ── Mosquitto
                                                          │
                                                    WSS / Wi-Fi
                                                          │
                                                     WT32-ETH01
                                                          │
                                              RJ45 · Wake-on-LAN
                                                          │
                                                       目标电脑
```

## 快速开始

准备一块 WT32-ETH01、独立 5 V 电源、支持 3.3 V TTL 电平的 USB 转串口工具、一根网线，以及一台可通过域名访问的 Linux 服务器。服务器需要 systemd、Nginx、Python 3、Mosquitto（支持 WebSocket）、OpenSSL 和 curl。准备好当前域名的 HTTPS 证书，固件默认信任随仓库提供的 ISRG 根证书。

### 1. 部署服务端

把仓库放到服务器，执行下列命令。将示例域名替换为自己的域名。

```bash
sudo bash server/deploy.sh wake.example.com
```

脚本安装专用的 `wt32-mqtt` 和 `wt32-wake` 服务，并在 `/opt/wt32-wol/secrets/` 生成凭据。把 [Nginx 示例](server/nginx.conf) 配置到该域名的 HTTPS 站点，替换示例域名和证书路径，再用 `sudo nginx -t` 检查配置并重载。已有对应站点时，将两个 `location` 加入该站点。

- `/wake` 接收浏览器开机请求。
- `/wake/mqtt` 为开机卡提供加密的 MQTT WebSocket 连接。
- `http-password` 是远程开机页面的登录密码。开机卡使用独立的 `board-password`，通过下一步的配置脚本写入。

### 2. 编译并烧录开发板

在 [firmware/src/main.cpp](firmware/src/main.cpp) 中，把 `broker` 的示例域名替换为自己的域名，并把 `targetMac` 改成目标电脑**有线网卡**的 MAC 地址。

串口工具的 TX 接开发板的 RX0，RX 接 TX0，GND 接 GND。板子通过 `5V` 和 `GND` 独立供电。若使用带电平参考输入的 FireDAP，把其 VREF 接板子的 `3V3`。断电后将 `IO0` 接 `GND`，再上电进入烧录模式。

```powershell
pio run -d firmware -e wt32-eth01 -t upload --upload-port COM3
```

把 `COM3` 改成实际串口。烧录结束后断电，移除 `IO0` 跳线并重新上电。

### 3. 初始化 Wi-Fi 和管理密码

保持串口连接。在 Windows PowerShell 中运行以下命令。这需要能通过 SSH 读取服务器上的设备凭据，例如使用已经配置 SSH 密钥的管理账号。

```powershell
.\firmware\configure-wifi.ps1 -Port COM3 -Server user@wake.example.com -ConfigureManagement
```

按提示输入一个能连接的 2.4 GHz Wi-Fi 和独立的有线管理密码。看到 `Settings saved` 后，等待开发板重启，随后可移除串口工具。

## 使用方法

### 直连网线管理 Wi-Fi

1. 将电脑的有线网口与开机卡直连，把电脑该网口的 IPv4 地址设为 `192.168.77.1`，子网前缀长度设为 `30`，网关留空。
2. 打开 [192.168.77.2](http://192.168.77.2)，用 `admin` 和初始化时设置的管理密码登录。
3. 点击**扫描附近网络**，选择一个 2.4 GHz 网络，也可以手动输入名称。输入密码后选择**连接并保存**。在已保存列表中可以切换或删除网络，板子启动时会尝试已保存的网络。

### 从外网开机

在目标电脑的 BIOS / UEFI 和有线网卡驱动中启用 Wake-on-LAN。将开机卡接到目标电脑的有线网口并保持供电。浏览器访问 `https://你的域名/wake`，使用用户名 `wake` 和服务器生成的开机密码登录。直接从地址栏访问时，支持相应导航标记的浏览器可触发开机；页面显示按钮时，点击**开机**。

页面提示“开机指令已提交”表示 MQTT broker 已接收指令。电脑能否从关机状态唤醒取决于主板、网卡和待机供电。首次部署时，建议先确认串口出现 `Ready for wake commands`，发送开机指令后出现 `Wake frame: ESP_OK`，再测试目标电脑实际关机后的唤醒。

## 技术栈与目录

| 目录 | 用途 | 技术 |
| --- | --- | --- |
| [`server/`](server/) | 接入外网请求、校验登录并发布开机指令 | Python 标准库、Mosquitto、Nginx、systemd |
| [`firmware/`](firmware/) | 保存和切换 Wi-Fi、有线配置、订阅开机指令并发送魔术包 | ESP32、Arduino / ESP-IDF、PlatformIO、LAN8720 |

服务端通过本机 MQTT 连接发布命令，开机卡通过 WSS 订阅。两端使用各自的 MQTT 账户及主题权限。命令带时间戳且不会保留，新连接时不会重放旧开机指令。Wi-Fi 配置保存在开发板的非易失存储中。
