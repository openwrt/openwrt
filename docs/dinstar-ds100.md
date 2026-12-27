# Dinstar DS100 128/256 MiB OpenWrt 固件

DS100 是独立的新板级支持，不复用 C8-660 的 DTS、镜像 profile 或板级包。
当前固件版本：V3（下一次更新使用 V4）。

## 硬件

- SoC：MediaTek MT7981B（2 × Cortex-A53）
- RAM：256 MiB
- SPI-NAND：128 MiB 或 256 MiB；2 KiB 页、128 KiB 擦除块、64 字节 OOB
- 以太网：MT7531AE 交换机，port 0–3 的 DTS label 依次为 `wan`、`lan1`、`lan2`、`lan3`，port 6 为 CPU
- 默认网络：`wan`（第一个 RJ45 口）作为 WAN，`lan1`–`lan3` 组成 LAN 网桥；设备没有专用 WAN 网口
- 蜂窝：USB 调制解调器，由 `luci-app-5gmodem` 管理，不再默认占用 WAN
- USB：USB3/XHCI 主机以及 USB 存储、USB 转串口、USB 网卡、USB HID 等常用驱动
- 无线：MT7976CN / MT7981 内置 Wi-Fi
- 音频：I2C ES8311，audio PA 控制线为 `es8311-pa-switch`

设备树：

- `target/linux/mediatek/dts/mt7981b-dinstar-ds100-128m.dts`
- `target/linux/mediatek/dts/mt7981b-dinstar-ds100-256m.dts`

镜像配置名：

- `dinstar_ds100-128m`（`IMAGE_SIZE := 125440k`）
- `dinstar_ds100-256m`（`IMAGE_SIZE := 256512k`）

## 闪存布局

两个版本共用以下前缀，只有 `ubi` 大小不同：

| 分区 | 起始 | 大小 |
|---|---:|---:|
| BL2 | `0x000000` | `0x100000` |
| u-boot-env | `0x100000` | `0x080000` |
| factory | `0x180000` | `0x200000` |
| FIP | `0x380000` | `0x200000` |
| ubi (128 MiB) | `0x580000` | `0x7a80000` |
| ubi (256 MiB) | `0x580000` | `0xfa80000` |

`factory` 的 0x0 处为 Wi-Fi 校准 EEPROM，0x4 处为 Wi-Fi MAC。
部分 DS100 的 0x24/0x2a（WAN/LAN MAC）还是空值，因此 `02_network` 会在
0x24/0x2a 无效时按 `0x4 + 2`、`0x4 + 3` 派生 LAN/WAN MAC，避免与无线 MAC
重复。MAC 仍从设备自身的 factory 分区读取，没有在固件中写死。

## 一个 FIP，两种布局

`bl-mt798x-dhcpd` 的 `ds100` 是一个 **multi-layout** 单 FIP 固件：U-Boot DTB
中的 `mtd-layout` 有两个条目，标签分别为 `128m` 和 `256m`。

构建命令：

```sh
BOARD=ds100 VERSION=2025 VARIANT=default \
  MULTI_LAYOUT=1 FIXED_MTDPARTS=1 ./build.sh
```

本次交付的 FIP 由 `tuqipei/bl-mt798x-dhcpd` 的 `ds100-fip` 分支、提交
`74371aab98fea472993de956278ee6cace8a35c4` 构建（GitHub 仓库 Actions run
`51958227686`，工作流 `build-fip.yml`），大小 985,004 字节，SHA-256
`77ced9fe152b408908efe7b05ec2a075b3528efcc330a121cb4812af5ac52bc2`。
其 U-Boot DTS 以原版 FIP（备份中的 `mtd4-FIP.bin`）内嵌的 U-Boot DTB 为
基线重建，保留原版 U-Boot 的时钟、pinctrl、SPI-NAND、GPT timer 和 MT7531
Ethernet 绑定，并补充：

- CPU 节点的 `mediatek,hwver = <&hwver>` 与 `0x08000000` hwver syscon；
- `psci`、`tick-timer`、`bootph-all`、`u-boot,bootconf` 等 U-Boot 2025.07 所需属性；
- `topmisc@11d10000`（`mediatek,mt7981-topmisc`）和 Ethernet 节点的
  `mediatek,infracfg` 引用，修复 `Unable to get reset ctrl for frame engine`；
- UART0/SPI0 的 clocks 改用当前 `mt7981-infracfg` provider 和 clock IDs，
  修复 `serial_mtk: baud clock not defined` / `No serial driver found`；
- GMAC0 的 phy-mode 改为 `2500base-x`，fixed-link 改为 2.5G，使当前
  MT7531 switch driver 正确初始化 SGMII CPU 端口，修复 TFTP ARP 无响应；
- `/mtd-layout` 的 `128m`/`256m` 两个条目。

原版 DTB 已包含 `gpt_dummy20m`、`timer@10008000` 和 `tick-timer`，因此不再
依赖之前从内核 DTS 添加的时钟/定时器节点。`/mtd-layout` 两个条目的 mtdparts
分别为 120M(ubi) 与 248M(ubi)。

在 U-Boot failsafe Web UI 中先选择与设备 NAND 容量一致的 MTD layout
（`128m` 或 `256m`），再升级对应的 OpenWrt sysupgrade 固件。
没有选择时使用第一个条目，即 `128m`。

布局切换不会自动改变正在运行的固件：128m 固件只能配合 `128m` layout，
256m 固件只能配合 `256m` layout。切换时要在 Web UI 里同时选对两者。

`build.sh` 同时会生成 BL2。除非需要替换原机 BL2，否则只刷 FIP 分区
（`mtd4`/FIP）；原厂 BL2 和新 FIP 的启动流程兼容。不要刷写或覆盖
`factory`（RF 校准/设备 MAC）。

## 固件构建

GitHub Actions 工作流：`.github/workflows/build-ds100.yml`。
它在 ubuntu runner 上：

1. 从 `tuqipei/luci-app-5gmodem` 拉取固定提交 `235e183f0d953cac18ba102b683196f86e7c657f`，
   生成 aarch64 QMI connector 二进制后放入 `package/luci-app-5gmodem`；
2. `feeds update -a`、`feeds install -a`；
3. 分别用 `dinstar_ds100-128m` 和 `dinstar_ds100-256m` 的 defconfig
   顺序构建（OpenWrt 的设备选择是 Kconfig 单选项，不能在同一 `.config`
   中同时选中两个设备）；
4. 上传两个 sysupgrade、manifest、buildinfo 以及 `luci-app-5gmodem` 包。

生成文件位于 `bin/targets/mediatek/filogic/`，名称包含
`dinstar_ds100-128m` 或 `dinstar_ds100-256m`。

本次交付的成功构建为 GitHub 仓库 Actions run `51919749115`，构建提交
`66d498683c75f9ff0022aa6afc5000a73a90fbf1`。生成的 sysupgrade 大小均为
16,496,910 字节，SHA-256 分别为：

- `dinstar_ds100-128m`：`499986f3c51ba3989b7fced18bb76afc385dbdfefe378c14689a7000bdb39f4a`
- `dinstar_ds100-256m`：`7bb0b43f5c4cdee1767b22e2641142a7c9c2d090e23c7eb3160011849e51b354`

本版为 V3：DTS 的 model 为 `Dinstar DS100 V3 ...`，rootfs 内含
`/etc/ds100-release`，内容为 `DS100_FIRMWARE_VERSION=V3`；下一次更新使用 V4。

manifest 共 262 个包，包含 `luci-app-5gmodem 4.2.32-r1`、`ds100 1.0-r1` 和
`luci-i18n-5gmodem-zh-cn 4.2.32-r1`；rootfs 中包含 qmi-connector（aarch64）
和 `fg360-mipc`。

## 首次登录

- 默认 LAN 地址：`192.168.1.1`
- 用户名：`root`
- 初始 root 密码为 `root`，由
  `package/ds100/files/etc/uci-defaults/99-ds100-root-password` 在首次启动时
  设置；登录后请立即在 LuCI 或 SSH 中修改。
- 登录 LuCI 后进入 **系统 → 管理 → 路由器密码** 修改 root 密码；
  也可以在 SSH 中执行 `passwd`。修改立即用于 LuCI 和 Dropbear。

## 5G 调制解调器

菜单中的 **调制解调器 / 5G 调制解调器** 使用 `luci-app-5gmodem`。
`package/ds100` 只负责上电时序：

- 上电时如果未发现 `/dev/ttyUSB2` 等 USB 设备，会拉低 `mod-reset`，
  给 `mod-powerkey` 一个约 2 秒的高脉冲，再等待模组枚举；
- 模组枚举后由 `luci-app-5gmodem`（Full，含 ModemManager/QMI/MBIM）
  自动识别并管理，不再运行原厂 `modem.sh` 里的强制 AT 拨号逻辑；
- 如果模组没有出现，可以查看 `/tmp/ds100-modem-power.log` 和
  `logread -e ds100-modem`。

## 注意

- 这是根据备份设备树、原厂 factory 数据和 MT7981 参考设计整理的板级支持，
  未在实体 DS100 上做刷写/射频/音频/蜂窝回归；刷写前请保留现有备份。
- 请只在对应 NAND 容量的设备上刷对应固件；128 MiB 与 256 MiB 的 sysupgrade
  不是同一个镜像，U-Boot 的 layout 也需要一致。
- 首次从原厂固件迁移时，不要使用原厂网页升级入口上传本固件；应按上面的
  FIP + U-Boot failsafe 流程操作，并先备份原厂 `BL2`、`factory`、`FIP`、
  `u-boot-env` 和 UBI。
- U-Boot failsafe Web UI 里选择的是 MTD layout（`128m`/`256m`），随后上传
  对应容量的 OpenWrt sysupgrade 文件；现在 OpenWrt 的网页固件升级只上传
  sysupgrade 文件，不需要在 LuCI 中另外选择 layout。
