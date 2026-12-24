# 小米智能摄像机 云台版 2K（`MJSXJ09CM` · 2025 版 `IPC029B03`）OpenIPC 适配说明

> 本目录对应 **2025 新版 `IPC029B03`（`SSC323` + `EN25QX128A` + `SC3338` + `SSW101B`）**。
>
> **隐私与合规说明**：本仓库**不包含**任何小米原厂 Bootloader（IPL/U-Boot）或设备唯一的 `factory` 分区（含 `mac`/`did`/`key`）。请务必先备份你自己机器的 16MB 原厂 ROM，再用 [`build_mjsxj09cm_rom.py`](build_mjsxj09cm_rom.py) 本地合成只属于你自己的刷机包。

---

## 零、先确认版本与硬件

![底部铭牌（敏感二维码/MAC/SN 已打码）](docs/01_bottom_label_redacted.jpg)

| 部件 | 实测规格（`IPC029B03`） |
| :--- | :--- |
| 整机型号 | 小米智能摄像机 云台版 2K（`MJSXJ09CM`，`CMIIT ID: 2020DP0651`，`5V⎓1A`） |
| 主板 A / B 丝印 | `4115A0161B1`（`2520`） / `LSAM059 J1-1` · `IPC029` · `B03` |
| 主控 SoC | SigmaStar `SSC323`（`I6B0` / `infinity6b0`，内置 64MB DDR2） |
| SPI NOR 闪存 | cFeon/ESMT **`QX128A-104HIP`**（`EN25QX128A`，16 MiB 3.3V，SOP-8 宽体，JEDEC `1C 71 18`） |
| 图像传感器 | SmartSens **`SC3338`**（I2C1 `0x60`，2304×1296；注意不是老教程说的 SC3335） |
| Wi-Fi 芯片 | SigmaStar `SSW101B`（USB `1b20:8888`，**`GPIO 14` 复位供电**） |
| 云台电机驱动 | `UTC2803M`（四相线圈 `GPIO 44~47`，轴复用 `GPIO 80/16`） |
| IR-CUT 驱动 | `UTC6208`（`GPIO 78/79`，脉冲 500ms 后归零） |
| 红外灯 PWM | `pwmchip0/pwm0`（`GPIO 52`，`period=120000`） |
| 音频功放 | `LPA 4890M`（`GPIO 15`，高电平使能） |
| 按键 / 指示灯 | 复位键 `GPIO 66`；蓝灯 `GPIO 76`；黄灯 `GPIO 77`；CPU 1.2GHz 电源轨 `GPIO 81` |

---

## 步骤详解

### 1. 摄像头拆解

![主板 A：SSC323 + SSW101B + UTC2803M + 电机/音麦接口](docs/02_pcb_a_overview.jpg)

![主板 B（QR 已打码）：IPC029 B03 + SC3338 + IR-CUT/UTC6208](docs/03_pcb_b_overview_redacted.jpg)

1. **完全拆壳并先拍照**：断电拆开底座外壳，取出主板 A 与主板 B。拔线前用手机拍张照，记住主板 A 上 **白色 5P `V-MOT`（俯仰电机）**、**黑色 5P `H-MOT`（水平电机）**、**`SPK`（喇叭）**、**`MIC`（麦克风）** 以及主板 B 的 **红黑 2P `IR-CUT`** 位置。
   > 小贴士：装回时务必把 `V-MOT` 插到底、所有螺丝拧紧（少装一颗固定螺丝可能导致俯仰传动卡死不动）。
2. **定位 16MB 闪存芯片 `EN25QX128A`**：翻转到主板 B（`LSAM059 J1-1 / IPC029 / B03`），找到印着 **`QX128A-104HIP`** 的 8 脚宽体芯片。
3. **排线红线对准小圆点（1 脚 `△`）**：芯片外壳与丝印三角 `△` 标记在 **PCB 外侧边缘**（见下图），CH341A 夹子带红线的一侧必须严丝合缝卡在 `△` 所在的 1 脚。

![16MB 闪存芯片 EN25QX128A 特写（Pin 1 三角 △ 朝向 PCB 外侧）](docs/04_flash_en25qx128a.jpg)

---

### 2. 固件刷入

1. **确认 CH341A 处于 SPI 模式（避坑）**：
   - 将 CH341A 跳线帽插到 **SPI 编程模式**（USB ID 为 `1a86:5512`），不要插在 TTL/UART 模式（`1a86:5523`）。
   - **断电刷机**：摄像头千万不要接 5V 电源，仅靠夹子供电，尽量直插电脑 USB 口减少供电跌落。
2. **连续读取两次原厂 16MB 闪存并校验一致**：
   ```bash
   flashrom -p ch341a_spi -c EN25QX128A -r stock_read1.bin
   flashrom -p ch341a_spi -c EN25QX128A -r stock_read2.bin
   shasum -a 256 stock_read1.bin stock_read2.bin
   cmp stock_read1.bin stock_read2.bin && echo "原厂备份校验一致"
   ```
   > 妥善本地保管 `stock_read1.bin`，**不要上传到网盘或 GitHub**。
3. **基于你的原厂备份合成专属 OpenIPC 16MB 镜像**：
   - 需要安装 `python3` 与 `squashfs-tools`（macOS：`brew install squashfs`；Ubuntu：`sudo apt install squashfs-tools`）。
   - 自动下载 OpenIPC 官方底包、注入 `SC3338` / `SSW101B` / `GPIO 14` 复位 / `mtd4` 环境 / `mjsxj09cm-ptz` 工具，并**原样保留你的 `boot` 与 `factory` 分区**：
   ```bash
   python3 targets/mjsxj09cm-b03/build_mjsxj09cm_rom.py \
     --stock stock_read1.bin \
     --ssid "你的2.4GWiFi名称" \
     --pass "你的WiFi密码" \
     --out-dir dist/mjsxj09cm-b03
   ```
   *(也可在 GitHub Actions 运行 **Build MJSXJ09CM (IPC029B03) OpenIPC Overlay** 获取免环境拆包组件。)*
4. **仅刷写可写区（`0x04f000..0xfdffff`，不动 `boot` 和 `factory`）**：
   ```bash
   flashrom -p ch341a_spi -c EN25QX128A \
     -l dist/mjsxj09cm-b03/flash.layout \
     -i openipc_rw \
     --noverify-all \
     --flash-contents stock_read1.bin \
     -w dist/mjsxj09cm-b03/openipc_mjsxj09cm_b03_16m.bin
   ```
   看到 `Verifying flash... VERIFIED.` 即刷写完成。断电取下夹子，按照片插回所有接口并**拧紧全部螺丝**。
5. **首次上电与免拆改 Wi-Fi**：
   - 浏览器打开 `http://<摄像头IP>/` 完成 OpenIPC 首次 EULA 确认与 `root` 密码设置；
   - 以后要改 Wi-Fi，只需在 FAT32/exFAT 的 TF 卡根目录放 `wlan.conf`（wpa_supplicant 格式），开机钩子 `/etc/rc.local` 会自动覆盖并重连。

---

### 3. 测试流程

按顺序完成以下 4 项实机验证，全部通过即可投入使用：

1. **网络与视频流**
   - 路由器后台或 `arp -a` 找到摄像头 IP（保留原厂 MAC），确认 `22 / 80 / 554` 端口开放；
   - 浏览器访问 `http://<摄像头IP>/image.jpg` 应输出清晰自然色 `1280×720` 快照；
   - VLC / `ffplay` 打开 `rtsp://root:<密码>@<摄像头IP>:554/stream=0`，应看到 `H.264 2304×1296@20fps` + `Opus 48kHz`。
2. **红外与夜视切换**
   - 打开 `http://<摄像头IP>/night/on`（应听到 `IR-CUT` 咔哒切换，画面转黑白）并测试红外灯 PWM：
     ```bash
     [ -d /sys/class/pwm/pwmchip0/pwm0 ] || echo 0 > /sys/class/pwm/pwmchip0/export
     echo 120000 > /sys/class/pwm/pwmchip0/pwm0/period
     echo 96000 > /sys/class/pwm/pwmchip0/pwm0/duty_cycle
     echo 1 > /sys/class/pwm/pwmchip0/pwm0/enable
     ```
   - 暗光下肉眼可见红外灯微红；恢复白天执行 `/night/off` 并将 `duty_cycle` 与 `enable` 置 `0`。
3. **双向语音（外放 + 麦克风）**
   - 麦克风录音/听音：访问 `http://<摄像头IP>/audio.pcm` 或 RTSP 音轨；
   - 外放测试（8kHz s16le 单声道 PCM）：
     ```bash
     curl -u root:<密码> -H "Content-Type: audio/x-raw" \
       --data-binary @tone_8k_s16le.pcm http://<摄像头IP>/play_audio
     ```
     *(注意：`/play_audio` 仅接受 `audio/x-raw` / `application/octet-stream`，直接传 WAV 会返回 `501`。)*
4. **云台双轴旋转（PTZ）**
   - 使用内置工具 [`mjsxj09cm-ptz`](rootfs_overlay/usr/bin/mjsxj09cm-ptz)（每次结束自动拉低全部线圈防发热）：
     ```bash
     mjsxj09cm-ptz pan +20 && sleep 1 && mjsxj09cm-ptz pan -20    # 水平往复归零
     mjsxj09cm-ptz tilt +15 && sleep 1 && mjsxj09cm-ptz tilt -15  # 俯仰往复归零
     mjsxj09cm-ptz stop                                           # 紧急断电所有线圈
     ```
   - 若遇到 `SSC323` 的 `GPIO 78~81` 在 `sysfs`/`debugfs` 里读回恒为 `1`，属驱动读回 quirks，不代表输出失败（实际电平可用 `devmem 0x1f002848 16` 核对）。
   - 若出现 `MI ERR: Alloc buf:vpe0-out0-1 in mma fail` 日志刷屏，可在打包时加 `--mma-size 0x1800000`（24MB）或 `0x1a00000`（26MB）。

---

## 已知避坑清单

- **千万不要设置 `backlightPin=14`**：Tapo C210 默认把 `GPIO 14` 当红外灯，但在 `MJSXJ09CM (IPC029B03)` 上 `GPIO 14` 是 `SSW101B` Wi-Fi 复位脚，一拉低就直接断网。
- **`GPIO 44~47` 线圈别常开**：脚本已内置 `trap` 退出自动归零，手动调试后务必把 `44/45/46/47/80/16` 全部拉低。
- **传感器认准 `sc3338`**：`ipcinfo -s` 会把芯片 ID `0x41cc` 误报成 `sc3336`，实际必须使用 `sensor_sc3338_mipi` + `/etc/sensors/sc3338.bin`（本打包脚本已写入 `mtd4`）。
- **俯仰不动先查螺丝和插头**：如果水平正常但垂直不动，先确认球体不在机械限位、主板 A 左侧白色 5P `V-MOT` 插到底且全部固定螺丝已拧紧。
