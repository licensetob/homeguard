# Huawei G55MI-A（和家亲）16MB OpenIPC 适配说明

> 本目录与根目录 **CMCC-V2 8MB 方案**（[`build_rom.py`](../../build_rom.py) / [`release/openipc_cmcc_v2_8m.bin`](../../release/openipc_cmcc_v2_8m.bin)）完全独立，互不影响。

---

## 一、必须先换主控再通电（防永久锁片！）

| 项目 | 原机出厂状态 | 改装要求 |
| :--- | :--- | :--- |
| 整机型号 | Huawei `G55MI-A`（和家亲智能摄像头） | 同主板，无网口，仅 Wi-Fi + TF 卡 + UART0 |
| 主控 SoC（板号 `U15`） | `110DC3020`（Hi/XM72050300，出厂烧录 OTP / 安全启动密钥） | **必须先更换为空白全新 `GK7205V300`**（OTP 未锁定） |
| 闪存芯片（板号 `U11`） | `ZB25VQ128`（16 MiB / 128 Mbit SPI NOR，SOIC-8） | **先在断电离线编程器上擦写 OpenIPC 16MB ROM，再焊回主板！** |
| Sensor（主板丝印 / 驱动） | SmartSens `SC403J`（2560×1440@25fps，2-lane MIPI，27MHz，I2C0 `0x60`） | 开源 clean-room `libsns_sc403j.so`（[`sensor_sc403j/`](sensor_sc403j/)） |
| Wi-Fi 芯片 | `Hi3881`（SDIO1 `0x10020000`，供电 `GPIO48 / GPIO6_0`） | 开源 `wifi-hi3881` 移植驱动 + 配套 `hi3881_fw.bin` / `wifi_cfg` |
| 云台电机 | `ULN2803AG` 双路四相步进电机 | Userspace `ptzd`（[`ptz/ptzd_g55.c`](ptz/ptzd_g55.c)，HTTP `8085` + UDP `18554`） |

> [!CAUTION]
> 换上全新的空白 `GK7205V300` 后，**千万不要**在闪存里仍残留原厂 Huawei/海思 ROM 的情况下首次上电！原厂 U-Boot/安全启动流程一旦触发 OTP 熔丝写入，空白 `GK7205V300` 也会被永久锁死。请务必按以下顺序操作：
> 1. **断电拆下/夹持 `U11`（`ZB25VQ128`）**，用 `tools/check_stock_rom.py` 先核对两份原厂备份一致；
> 2. **用编程器整片擦除 `U11` 并刷入 16 MiB OpenIPC ROM**；
> 3. **确认 `GK7205V300` 焊接无连锡、供电正常后再通电**，通过 UART0（115200）或 TF 卡 `/wifi.txt` 配网验证。

---

## 二、两种构建产物说明

| 构建方式 | 生成文件名 | 包含能力 |
| :--- | :--- | :--- |
| **GitHub Actions（推荐，全功能完整版）** | `openipc_g55mi_a_16m.bin` | 完整包含 `u-boot` + `64K env` + `OpenIPC 4.9.37 内核` + `hi3881.ko` + `libsns_sc403j.so` + `ptzd` + TF卡 `/wifi.txt` + IR-Cut/PWM/LSADC |
| **本地快速 Bring-up 构建（macOS/无交叉工具链环境）** | `openipc_g55mi_a_16m_bringup.bin` | `u-boot` + `64K env` + `OpenIPC 4.9.37 内核` + 全部硬件初始化/配网脚本，可用于新焊 `GK7205V300` 首次安全点亮 UART / TF 卡，不含须交叉编译的 `hi3881.ko` / `libsns_sc403j.so` / `ptzd` |

### 1. 一键在 GitHub Actions 生成完整 16MB 固件（零本地配置）

1. 将仓库 Fork 或推送到你的 GitHub；
2. 打开 **Actions → Build G55MI-A OpenIPC 16M ROM → Run workflow**；
3. 可选填写兜底 `wifi_ssid` / `wifi_pass`（默认 `OpenIPC` / `12345678`，日常依然建议插 FAT32 TF 卡根目录放 `wifi.txt`）；
4. 下载产物 **`openipc-g55mi-a-16m-rom`** 中的 `openipc_g55mi_a_16m.bin` 与 `SHA256SUMS.txt`。

### 2. 本地 Linux 交叉编译（可选）

安装 OpenIPC `toolchain.goke-gk7205v200.tgz` 与 `squashfs-tools` 后，参照 [`.github/workflows/build-g55mi-a-rom.yml`](../../.github/workflows/build-g55mi-a-rom.yml) 编译出 `ptzd`、`libsns_sc403j.so`、`hi3881.ko` 及配套 `hi3881_fw.bin`，再执行：

```bash
python3 targets/g55mi-a/build_g55mi_a_rom.py \
  --require-complete \
  --ptzd path/to/ptzd \
  --sns-lib path/to/libsns_sc403j.so \
  --hi3881-ko path/to/hi3881.ko \
  --hi3881-fw path/to/hi3881_fw.bin
```

仅生成/验证 Bring-up 安全点亮包：

```bash
python3 targets/g55mi-a/build_g55mi_a_rom.py --allow-bringup
```

---

## 三、刷写前安全检查

在将镜像写入编程器前，先校验手上的镜像文件与目标匹配：

```bash
# 检查原厂备份（应提示 DANGER/不可直接混刷）
python3 tools/check_stock_rom.py stock_backup.bin

# 校验将要写入 U11 的 16MB OpenIPC 镜像
python3 tools/check_stock_rom.py release/openipc_g55mi_a_16m_bringup.bin --expect-openipc
```
