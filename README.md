# WT32 Wake Bridge

WT32 Wake Bridge 是一款基于 **WT32-ETH01** 的开机卡。出门后需要用家里的电脑，打开浏览器就能远程唤醒它。开机卡平时独立供电，通过 Wi-Fi 接收开机指令，再从网口把指令发给电脑。

换了地方或换了路由器，用一根网线把电脑和开机卡直连，就能在网页里扫描附近的 Wi-Fi、添加新网络，也能在已保存的网络之间切换。配置会保存在板子上，**无需重新烧录固件**。

![已接上网线和独立电源的 WT32-ETH01 开机卡](docs/wt32-eth01.jpg)

## 快速开始

开始前，先准备这些东西。

1. **WT32-ETH01 开发板**，用作开机卡。
2. **独立的 5 V 电源**，让开机卡在电脑关机后继续工作。
3. **支持 3.3 V TTL 电平的 USB 转串口工具和杜邦线**，用于首次烧录和初始化。烧录电脑需安装 PlatformIO，下面用 Windows PowerShell 演示初始化。
4. **一根 RJ45 网线**，用来直连目标电脑。
5. **一台可通过域名访问的 Linux 服务器**，准备好该域名的 HTTPS 证书。服务器需要 systemd、Nginx、Python 3、支持 WebSocket 的 Mosquitto，以及 OpenSSL 和 curl。固件默认信任随仓库提供的 ISRG 根证书。

### 1. 部署服务端

把仓库克隆到服务器，在仓库目录下运行这条命令，把示例域名换成自己的。

```bash
sudo bash server/deploy.sh wake.example.com
```

脚本会安装 `wt32-mqtt` 和 `wt32-wake`，并把生成的凭据存到 `/opt/wt32-wol/secrets/`。接着参考 [Nginx 示例](server/nginx.conf) 配置 HTTPS 站点，换成自己的域名和证书路径。如果这个站点已经在用，把示例里的两个 `location` 加进去即可。改完先运行 `sudo nginx -t` 检查，再重载 Nginx。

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

烧录后先留着串口线，在 Windows PowerShell 中运行下面的命令。把串口和服务器账号换成自己的，脚本会通过 SSH 读取开机卡的 MQTT 密码。使用已配置 SSH 密钥、并且能读取该凭据的账号。

```powershell
.\firmware\configure-wifi.ps1 -Port COM3 -Server user@wake.example.com -ConfigureManagement
```

跟着提示输入 2.4 GHz Wi-Fi 的名称和密码，再为有线配置页设一个独立的管理密码。看到 `Settings saved` 后，等开发板重启，就可以拔掉串口线了。

## 使用方法

### 直连网线管理 Wi-Fi

1. 将电脑的有线网口与开机卡直连，把电脑该网口的 IPv4 地址设为 `192.168.77.1`，子网前缀长度设为 `30`，网关留空。
2. 打开 [192.168.77.2](http://192.168.77.2)，用 `admin` 和初始化时设置的管理密码登录。
3. 点击**扫描附近网络**，选择一个 2.4 GHz 网络，也可以手动输入名称。输入密码后选择**连接并保存**。在已保存列表中可以切换或删除网络，板子启动时会尝试已保存的网络。

![有线 Wi-Fi 配置页预览](docs/wifi-configuration.png)

*配置页预览，使用示例网络名称。*

### 从外网开机

在目标电脑的 BIOS / UEFI 和有线网卡驱动中启用 Wake-on-LAN，然后用网线把开机卡接到电脑，给开机卡保持供电。

需要开机时，在浏览器地址栏输入 `https://你的域名/wake`，用用户名 `wake` 和部署时生成的开机密码登录。通过地址栏直接访问可以触发开机。如果看到**开机**按钮，点一下即可。页面会提示“开机指令已提交”。

## 技术原理

![外网开机流程图，从远程浏览器经服务器和开机卡到目标电脑](docs/architecture.png)

浏览器访问 `/wake` 后，Nginx 把 HTTPS 请求交给 Python 网关。网关验证登录，再通过本机 MQTT 连接把开机指令发布到 Mosquitto。开机卡通过 Wi-Fi 和加密的 WebSocket（WSS）订阅指令，收到后用 RJ45 直连网线向目标电脑发送 Wake-on-LAN 魔术包。

- **服务端**使用 Nginx、Python 标准库和 Mosquitto，由 systemd 管理。网关和开机卡使用独立的 MQTT 账户，分别负责发布和订阅。 [服务端代码](server/)
- **开发板端**基于 ESP32，使用 Arduino 和 ESP-IDF 开发，借助 LAN8720 处理有线以太网，通过 PlatformIO 构建。网口同时提供本地配置页，保存的 Wi-Fi 配置在断电后也会保留。 [固件代码](firmware/)
