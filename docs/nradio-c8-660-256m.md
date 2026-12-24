# NRadio C8-660 256MiB SPI-NAND OpenWrt 固件

## 硬件配置

- SoC：MediaTek MT7981B（2 × Cortex-A53）
- RAM：256 MiB
- SPI-NAND：256 MiB，128 KiB 擦除块，2 KiB 页
- 以太网：MT7531 AE 交换机
  - port 0：WAN
  - port 1–3：LAN1–LAN3
  - port 6：CPU，2500base-x fixed-link
  - 网口使用 MT7531 内置 PHY，无外置 PHY 芯片
- 蜂窝模块：Quectel RG200U-CN（USB）
- 无线：MT7976CN / MT7981 内置 Wi-Fi

对应的设备树为
`target/linux/mediatek/dts/mt7981b-nradio-c8-660-256m.dts`，镜像配置名为
`nradio_c8-660-256m`。

## 闪存布局

| 分区 | 起始 | 大小 |
|---|---:|---:|
| BL2 | `0x000000` | `0x100000` |
| u-boot-env | `0x100000` | `0x80000` |
| factory | `0x180000` | `0x180000` |
| bdinfo | `0x300000` | `0x80000` |
| FIP | `0x380000` | `0x200000` |
| ubi | `0x580000` | `0xFA80000` |

`ubi` 结尾为 `0x10000000`（256 MiB），`IMAGE_SIZE` 为 `256512k`。

## 固件与刷写

- GitHub Actions 工作流：`.github/workflows/build-c8-660-256m.yml`
- 手动触发：Actions → `Build C8-660 256MiB Firmware` → Run workflow
- 生成的 sysupgrade 镜像位于 `bin/targets/mediatek/filogic/`，上传到工作流
  artifact `c8-660-256m-firmware-<run_number>`。
- 升级命令示例（在设备上执行）：

```sh
sysupgrade -n /tmp/openwrt-mediatek-filogic-nradio_c8-660-256m-squashfs-sysupgrade.bin
```

`-n` 会丢弃旧的 OpenWrt 配置。该固件不包含新的 BL2/FIP，使用设备现有的
bootloader 刷写 `ubi` 分区即可。

## 首次登录

- 默认 LAN 地址：`192.168.1.1`
- Web 后台：`http://192.168.1.1/`，菜单 **网络 → RG200U-CN 5G**，或直接打开
  `http://192.168.1.1/cgi-bin/luci/admin/network/rg200u`
- 用户名：`root`
- 初始 root 密码在构建后的镜像中通过首次启动的 uci-defaults 设置，不在本仓库
  中保存明文。

## RG200U-CN 管理功能

管理程序位于 `package/rg200u`，命令为 `/usr/bin/rg200u-ctl`：

```text
rg200u-ctl status
rg200u-ctl at AT+CSQ
rg200u-ctl set-apn <apn> <user> <password> <auth> <cid>
rg200u-ctl dial
rg200u-ctl disconnect
rg200u-ctl reboot-modem
rg200u-ctl set-usbnet <ncm|ecm|mbim|rndis>
rg200u-ctl set-nat <nic|router|bridge>
rg200u-ctl bind
```

LuCI 页面提供以下功能：

- 模块型号、固件版本、IMEI、SIM 卡状态
- 注册状态、运营商、网络类型、频段、CSQ/QCSQ 信号
- 数据网卡、IPv4/IPv6、USB 模式和 NAT 模式
- APN 保存与应用、拨号/断开、模块重启
- NCM / ECM / RNDIS / MBIM 模式切换
- 网卡 / 路由 / 网桥 NAT 模式切换
- AT 命令调试终端

首次启动时 `90-rg200u` 会把 `rg200u` 加入 `wan` 防火墙区域。NCM、ECM 和
RNDIS 模式下，热插拔脚本会自动发现 USB 以太网设备并将其绑定到 UCI 接口
`rg200u`（DHCP 客户端）；MBIM/QMI 模式需要额外的协议配置。

## 构建说明

1. 运行工作流前会执行 `./scripts/feeds update -a` 和 `./scripts/feeds install -a`。
2. `.config` 种子启用目标设备
   `CONFIG_TARGET_mediatek_filogic_DEVICE_nradio_c8-660-256m=y`。
3. 为使用 `microcom` 访问 AT 串口，构建配置启用 BusyBox 自定义选项并开启
   `CONFIG_BUSYBOX_CONFIG_MICROCOM=y`。
4. 镜像内置 LuCI 及本仓库的 `luci-app-rg200u`、`rg200u` 软件包。
