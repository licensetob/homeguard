# OpenIPC 开源固件 — 中国移动 CMCC-V2 守护版

将闲置的 **中国移动 / 和家亲 智能摄像头 V2 守护版（CMCC-V2）** 刷入开源 **OpenIPC**，彻底脱离原厂云服务与绑定限制，开箱支持局域网 **RTSP / MJPEG 视频流**、**日夜红外自动切换与防发红校正**、**云台电机 HTTP 控制** 以及 **TF 卡免编译配网**。

> 本仓库已完全脱敏，不含任何个人备份固件、MAC/SN、Wi-Fi 密码或私钥信息。

---

## 一、适用硬件确认（刷机前必看）

拆机核对主板芯片，须与以下规格一致：

| 部件 | 型号 / 规格 |
| :--- | :--- |
| 整机型号 | 中国移动 CMCC-V2 守护版（和家亲） |
| 主控 SoC | SigmaStar MSC313E |
| 图像传感器 | GC2063 |
| Wi-Fi 模块 | RTL8188FU（GPIO16 供电控制） |
| SPI NOR 闪存 | **XM25QH64C**（8MB，SOIC-8） |
| 云台电机 | ULN2803LV 驱动四相步进电机（Pan/Tilt 复用） |

---

## 二、固件已集成特性

- **开箱直刷 8MB 完整镜像**：[`release/openipc_cmcc_v2_8m.bin`](release/openipc_cmcc_v2_8m.bin)（校验值见 [`release/SHA256SUMS.txt`](release/SHA256SUMS.txt)）
- **XM25QH64C 闪存补丁内核**：修复原版 OpenIPC 无法识别 XM25QH64C 导致的启动卡死问题
- **RTL8188FU 无线网卡驱动 + 断线重连守护**：开机自动拉起 `GPIO16` 供电并加载 `8188fu.ko`
- **日夜红外切换 & 防发红校正**：内置 `etc/majestic.yaml` 正确极性（`irCutPin1: 78`、`irCutPin2: 19`、`backlightPin: 36`）与 `libcmcc_iq.so`（`LD_PRELOAD` 自动加载 `day.bin` / `night.bin`）
- **纯用户态云台控制服务 `ptzd`**：开机自启监听 `0.0.0.0:8085`，无需额外内核模块，移动结束自动断电释放线圈
- **灵活免编译配网**：内置 TF 卡 `wifi.txt` 自动导入脚本（`S39wifi_sd`）+ 默认热点 `OpenIPC / 12345678` 兜底

---

## 三、3 种灵活配网方式

### 方式 1：TF 卡 `wifi.txt` 自动导入（推荐，无需重编译）
1. 准备一张 **FAT32** 格式的 TF 卡，参考 [`wifi.txt.example`](wifi.txt.example) 在根目录创建 `wifi.txt`：
   ```ini
   SSID=家里WiFi名称
   PASS=家里WiFi密码
   ```
   > 开放无密码网络将 `PASS=` 留空即可。
2. 刷机后插卡上电，约 10 秒后开机脚本 `S39wifi_sd` 会自动解析并写入 `/etc/wlan.conf`（与 U-Boot `wlanssid` / `wlanpass` 环境变量），连上路由器后 **TF 卡可以直接拔掉**；以后更换路由器只需再插卡启动一次。

### 方式 2：默认热点兜底（无 TF 卡可用）
固件默认预置公开 Wi-Fi：`SSID = OpenIPC`，`PASS = 12345678`。
1. 用手机临时开一个名为 `OpenIPC`、密码 `12345678` 的 2.4GHz 热点；
2. 摄像头上电自动连接后，查看热点已连接设备 IP，在浏览器打开 `http://<摄像头IP>` 进入 OpenIPC 后台修改家里 Wi-Fi 并保存。

### 方式 3：GitHub Actions 免费在线定制专属 ROM（零本地环境）
1. 点击仓库右上角 **Fork** 到自己的 GitHub 账号；
2. 打开你 Fork 仓库的 **Actions → Build CMCC-V2 OpenIPC ROM → Run workflow**；
3. 填入你的 `wifi_ssid` 和 `wifi_pass`，等待约 30 秒即可在 **Artifacts** 下载内置好你家 Wi-Fi 的专属 `openipc_cmcc_v2_8m.bin`。

本地也可直接定制打包（需安装 `squashfs-tools`）：
```bash
python3 build_rom.py --ssid "你的WiFi" --pass "你的密码"
```

---

## 四、CH341A 刷机方法

> **警告**：刷机前请务必断电操作，并**连续读取两次原厂 8MB 闪存并校验一致后妥善保管**（原厂固件含每台设备唯一的 MAC/SN/绑定码，请勿外传）。

### 1. 备份原厂固件（使用 `flashrom` 示例）
```bash
flashrom -p ch341a_spi -r stock_read1.bin
flashrom -p ch341a_spi -r stock_read2.bin
cmp stock_read1.bin stock_read2.bin && echo "备份校验一致"
```

### 2. 刷入 OpenIPC 通用 8MB ROM
```bash
flashrom -p ch341a_spi -w release/openipc_cmcc_v2_8m.bin
```
*(也可以使用 `SNANDer` / `NeoProgrammer` 等工具，选择 8MB SPI NOR 芯片 `XM25QH64C` 直接写入。)*

### 3. 串口调试（可选）
[`tools/`](tools/) 目录提供了基于 CH341A 的 UART 捕获与交互辅助脚本（`ch341_uart_capture.py` / `ch341_uart_term.py`），可用于查看 U-Boot / 内核启动日志。

---

## 五、常用接口与使用说明

摄像头连入局域网后（默认 Web 后台账号 `root`，首次登录建议及时修改密码）：

- **OpenIPC Web 管理后台**：`http://<摄像头IP>/`
- **RTSP 主码流**：`rtsp://<摄像头IP>:554/stream=0`
- **RTSP 子码流**：`rtsp://<摄像头IP>:554/stream=1`
- **MJPEG 预览流**：`http://<摄像头IP>/mjpeg`
- **云台控制 HTTP API（端口 `8085`）**：
  - 查询当前状态与坐标：`GET http://<摄像头IP>:8085/status`
  - 相对移动：`GET http://<摄像头IP>:8085/move?dx=300&dy=0`（水平最大 `3750`，垂直最大 `630`）
  - 急停并断电线圈：`GET http://<摄像头IP>:8085/stop`
  - 归中回零：`GET http://<摄像头IP>:8085/home`
  - 预置位管理：`GET http://<摄像头IP>:8085/preset?action=save&name=home` / `goto` / `list`
  - 夜视模式切换：`GET http://<摄像头IP>:8085/night?mode=auto|on|off`

---

## 六、目录结构

```text
.
├── .github/workflows/build-rom.yml  # GitHub Actions 免费在线构建专属 ROM
├── blobs/                           # U-Boot、XM25QH64C 内核、OpenIPC rootfs、RTL8188FU 与 GC2063 驱动
├── release/
│   ├── openipc_cmcc_v2_8m.bin       # 预编译通用 8MB NOR 直刷 ROM
│   └── SHA256SUMS.txt               # 镜像 SHA-256 校验值
├── src/
│   ├── iq/                          # 防偏红/日夜 ISP IQ 校正库源码与 bin（cmcc_iq.c）
│   └── ptz/                         # 纯用户态云台控制守护进程源码与二进制（ptzd.c）
├── tools/                           # CH341A UART 调试脚本
├── build_rom.py                     # 跨平台可移植 ROM 打包脚本（macOS / Linux）
├── wifi.txt.example                 # TF 卡配网文件示例
└── LICENSE                          # MIT License
```

---

## 致谢

基于开源项目 [OpenIPC](https://github.com/OpenIPC) 构建；硬件逆向与适配代码以 MIT 协议开源，相关硬件二进制模块版权归原权利人所有。仅供学习与个人设备再利用，请勿用于非法用途。
