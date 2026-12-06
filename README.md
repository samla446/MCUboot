# Zephyr + MCUboot 串口 OTA 与自动回滚

在 STM32H563ZI（NUCLEO-H563ZI）上，基于 **Zephyr sysbuild + MCUboot** 实现的双槽（A/B）固件升级：

- PC 通过**串口**把固件包发给设备，设备**自己**擦写备份槽（slot1），不破坏正在运行的固件
- 写完立即读回校验 CRC，确认无误后请求 MCUboot 在下次启动时交换两槽数据并**试运行**新固件
- 应用自检通过后调用确认接口，新固件转为永久
- **若未确认，下次启动自动回滚到旧固件**，保证设备不会变砖

> 这是用于学习 MCUboot / OTA 机制的可运行工程，不是量产固件：没有身份认证、没有加密、签名使用开发密钥，传输层是裸串口（无重传、无流控）。

---

## 1. 硬件与环境

| 项目 | 版本 |
| --- | --- |
| 开发板 | NUCLEO-H563ZI（STM32H563ZI，Cortex-M33，2 MB Flash，8 KB 擦除扇区） |
| 串口 | USART3 → ST-Link 虚拟串口，115200 8N1 |
| RTOS | Zephyr `v4.4.0-14354-g434233e9751e` |
| 工具 | west 1.5.0、Zephyr SDK 1.0.1、CMake 3.28+、Python 3 + pyserial |
| Bootloader | MCUboot（随 Zephyr 工作区提供），RSA-2048 **开发用密钥** |

---

## 2. 目录结构

本仓库只包含**应用工程**，Zephyr 与 MCUboot 由 west 工作区提供（不纳入版本管理）。

```text
.
├── CMakeLists.txt        # 标准 Zephyr 应用，sysbuild 按目录名注册为镜像 mcuboot_ab
├── prj.conf              # 基础配置 + A 版本号 v1.0.0
├── prj_b.conf            # B 版本号 v1.1.0（叠加在 prj.conf 之上）
├── src/main.c            # 应用：LED 心跳、UART 中断接收、CRC 校验、流式写 slot1、确认镜像
├── tools/send_image.py   # PC 端发送脚本：加帧头、算 CRC32、串口发送
└── .gitignore
```

---

## 3. Flash 分区

由板级 devicetree 定义（`nucleo_h563zi-common.dtsi`），bootloader、应用、签名工具三处共用同一份分区表。

| 区域 | 起始地址 | 大小 | 说明 |
| --- | --- | --- | --- |
| `boot_partition` | `0x0800_0000` | 64 KB | MCUboot，复位向量所在处，永不移动 |
| `slot0_partition` (image-0) | `0x0801_0000` | 960 KB | 应用启动槽 |
| `slot1_partition` (image-1) | `0x0810_0000` | 960 KB | 备份/升级槽 |
| `storage_partition` | `0x081F_0000` | 64 KB | 板级预留，本工程未使用 |

镜像内部还有 `0x400` 字节的 MCUboot 镜像头（magic `0x96f3b83d`、版本、长度、TLV 签名），代码实际入口是槽基址 + `0x400`。

> ⚠️ **本板默认交换模式为 `SWAP_USING_OFFSET`**（板级 DTS 没有 scratch 分区）。该模式下 **slot1 的第一个扇区被交换算法占用**，镜像必须写在 `0x0810_0000 + 0x2000 = 0x0810_2000`。写错地址时 MCUboot 会报：
>
> ```text
> E: Secondary header magic detected in first sector, wrong upload address?
> ```

由此得到本工程写升级包的两条铁律：

| 操作 | 起始偏移 | 原因 |
| --- | --- | --- |
| **擦除** slot1 | **`0`** | 第一个扇区可能有上一次交换的残留，带着 magic 会触发 `wrong upload address` |
| **写入**镜像 | **`0x2000`** | 第一个扇区是交换算法的工作区，不能放数据 |

---

## 4. 升级流程

```mermaid
flowchart TD
    PC["PC: send_image.py"] -->|"敲 's' + 12 字节帧头 + 固件包"| IRQ["UART 中断 + 环形缓冲"]
    IRQ --> CRC{"长度合法?"}
    CRC -->|否| DROP["丢弃, 回到主循环"]
    CRC -->|是| ERASE["擦除 slot1 (从偏移 0)"]
    ERASE --> STREAM["边收边写 (256 B/块, 16 字节对齐, 增量 CRC)"]
    STREAM --> VERIFY{"传输 CRC 与读回 CRC 一致?"}
    VERIFY -->|否| FAIL["报错, 不请求升级"]
    VERIFY -->|是| REQ["boot_request_upgrade(false) → TEST"]
    REQ --> RESET["复位"]
    RESET --> SWAP["MCUboot 交换两槽数据, 跳 slot0"]
    SWAP --> NEW["新固件运行"]
    NEW --> CONF{"调用 boot_write_img_confirmed?"}
    CONF -->|是| OK["镜像转为永久"]
    CONF -->|否| REV["下次复位自动回滚"]
```

四种状态：

| 升级请求 | 应用是否确认 | 结果 |
| --- | --- | --- |
| 无 | — | 一直运行 slot0 |
| `boot_request_upgrade(false)`（TEST） | 未确认 | 试运行一次，下次复位自动回滚 |
| `boot_request_upgrade(false)`（TEST） | 已确认 | 永久保留新固件 |
| `boot_request_upgrade(true)`（PERMANENT） | — | 直接永久，无回滚窗口 |

关键点：**MCUboot 的跳转地址是编译期常量，永远跳 slot0**（`chainload address offset: 0x10000`）。"切到新固件"是通过**交换两槽数据**实现的，不是改跳转目标——因为应用只链接到 slot0 的地址。

交换的具体做法：bootloader 以 8 KB 扇区为单位，用 slot1 的第一个扇区当临时工位，逐块"先擦后写"地搬运；每搬完一步在 trailer 区写进度标记，因此**交换过程中断电可以从断点续搬**，不会变砖。

---

## 5. 串口协议

PC → 设备，二进制格式（小端）：

| 字段 | 长度 | 内容 |
| --- | --- | --- |
| magic | 4 B | `'U' 'P' 'G' '1'`（按小端读出为 `0x31475055`） |
| length | 4 B | 固件包字节数 |
| crc32 | 4 B | 载荷的 CRC32（IEEE 802.3，与 `zlib.crc32` 一致） |
| payload | length B | `zephyr.signed.bin` 原始内容 |

设备端在字节流中滑动搜索 magic，因此按 `s` 时残留的回车/换行不会影响解析。

命令一览：

| 按键 | 功能 |
| --- | --- |
| `s` | 进入接收模式（30 秒内等待帧头），收完自动校验并写入 slot1 |
| `u` | 请求 MCUboot 下次启动时试运行 slot1（`boot_request_upgrade(false)`） |
| `r` | 打印 slot1 偏移 `0x2000` 和 `0x0000` 处各 32 字节，用于检查镜像头 |

---

## 6. 关键配置

`prj.conf`：

```conf
CONFIG_GPIO=y

# 应用需要自己读写 Flash（写 trailer / 写升级包）
CONFIG_FLASH=y
CONFIG_FLASH_MAP=y
CONFIG_STREAM_FLASH=y
CONFIG_IMG_MANAGER=y

# crc32_ieee() 用于校验固件包
CONFIG_CRC=y

# UART 中断接收 + 环形缓冲（避免打印时丢字节）
CONFIG_UART_INTERRUPT_DRIVEN=y
CONFIG_RING_BUFFER=y

CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION="1.0.0+0"
```

> 若缺少 `IMG_MANAGER` 那几项，`boot_request_upgrade()` 等接口无法工作，生成的 `.config` 里连 `CONFIG_FLASH` 都不会有。

`prj_b.conf`（只放与 A 不同的项，叠加使用）：

```conf
CONFIG_MCUBOOT_IMGTOOL_SIGN_VERSION="1.1.0+0"
```

构建时 sysbuild 自动选用：`SB_CONFIG_BOOTLOADER_MCUBOOT=y`、`SB_CONFIG_MCUBOOT_MODE_SWAP_USING_OFFSET=y`。

---

## 7. 构建与验证

以下命令在 west 工作区根目录执行，`<repo>` 指本仓库路径。

### 7.1 编译 A（v1.0.0）

```bash
west build -b nucleo_h563zi --sysbuild <repo> -d build_a
```

产物：`build_a/mcuboot_ab/zephyr/zephyr.signed.bin`（sysbuild 下产物在**镜像子目录**里，不在 `build_a/zephyr/`）。

### 7.2 编译 B（v1.1.0，即要推送的升级包）

```bash
west build -b nucleo_h563zi --sysbuild <repo> -d build_b \
  -- "-DSB_CONFIG_BOOTLOADER_MCUBOOT=y" "-DEXTRA_CONF_FILE=prj_b.conf"
```

验证签名版本：

```bash
grep -o "imgtool.py sign --version [0-9.]*" build_b/mcuboot_ab/build.ninja
```

### 7.3 烧录 A（含 bootloader）

```bash
west flash -d build_a
```

### 7.4 串口 OTA

关闭串口监视器（脚本要独占端口），然后：

```bash
python <repo>/tools/send_image.py COM10 build_b/mcuboot_ab/zephyr/zephyr.signed.bin
```

脚本会自动：发送 `s` 触发接收模式 → 等设备就绪 → 发帧头 + 数据 → 打印设备输出。

> 设备主循环每 1 秒才轮询一次环形缓冲，所以脚本在发送 `s` 后等待 1.5 秒；帧头与数据之间**不再需要**间隔——中断 + 环形缓冲已经吸收了设备打印期间的瞬时突发。

### 7.5 切换与确认

```text
A: keys: u=request upgrade, r=read slot1, s=receive image
```

1. 看到 `[w] verify: ... -> OK` 后，敲 `r` 检查 `slot @0x2000` 的 magic 和版本（可选）
2. 敲 `u`，应用打印 `boot_request_upgrade() -> 0`
3. 按复位 → MCUboot 交换 → 运行 v1.1.0
4. 新固件启动后调用 `boot_write_img_confirmed()`，下次复位不再回滚

---

## 8. 实测日志

**OTA 接收 + 写入：**

```text
[s] waiting for header (30s) ...
[s] receiving 27084 bytes ...
[w] erase 0xa000 bytes ...
[w] erase rc=0
[w] streaming 27084 bytes ...
[s] crc exp=0xa5e5d17d got=0xa5e5d17d -> OK
[w] verify: exp=0xa5e5d17d got=0xa5e5d17d -> OK
```

**切换成功：**

```text
I: Image index: 0, Swap type: test
I: Starting swap using offset algorithm.
I: Bootloader chainload address offset: 0x10000
I: Image version: v1.1.0
```

**未确认，复位后自动回滚：**

```text
I: Image index: 0, Swap type: revert
I: Starting swap using offset algorithm.
I: Image version: v1.0.0
```

> 复现回滚：注释掉 `main.c` 中的 `boot_write_img_confirmed()` 后重新编译 B 并走一遍 OTA，再复位一次即可看到自动回滚。当前源码保留该调用，升级默认永久生效。

日志字段速查：

| 字段 | 含义 |
| --- | --- |
| `magic` | `unset` 无人请求升级 / `good` 已请求 |
| `swap_type` | `0x1 none` / `0x2 test` / `0x3 perm` / `revert` |
| `image_ok` | `SET` 已确认 / `UNSET` 未确认 |
| `Image version` | 实际启动的版本（判断 A/B 的唯一依据） |

---

## 9. 踩坑记录

1. **sysbuild 产物路径**：每个镜像一个子目录（`build/<镜像名>/zephyr/`），根目录的 `build/zephyr/` 只有配置。
2. **offset 模式的地址**：镜像写 `0x0810_2000`，擦除却要从 `0x0810_0000` 开始，二者不能混用。
3. **Kconfig 依赖**：应用默认不能写 Flash，需要 `FLASH / FLASH_MAP / STREAM_FLASH / IMG_MANAGER`；CRC 需要 `CONFIG_CRC`。
4. **版本号配置拼写**：`CONFIG_MCUBOOT_IMTOOL_SIGN_VERSION` 少写一个 `G` 不会报错，只会静默失效、版本停在 `0.0.0+0`。
5. **UART 丢字节**：轮询模式下，帧头解析完立刻 `printk`，打印期间到达的字节会因硬件 FIFO 溢出而丢失；改用中断 + 环形缓冲后解决。
6. **设备轮询周期**：主循环 1 秒才读一次环形缓冲，超过这个时间没按 `s`（或没发 `s`），设备不会进入接收模式。
7. **PowerShell 参数拆分**：`-DEXTRA_CONF_FILE=prj_b.conf` 需要整条加引号；而 `STM32_Programmer_CLI -e [...]` 反而要把方括号和地址拆成独立参数。
8. **`FIXED_PARTITION_ID` 已弃用**：Zephyr 4.4 起改用 `PARTITION_ID(label)`。
9. **`CONFIG_UART_INTERRUPT_DRIVEN` 缺失**：只开 `CONFIG_RING_BUFFER` 不开它，`uart_irq_*` API 编译能过但运行空转，`s` 永远收不到——和 IMGTOOL 拼写错同类"静默失效"。
10. **中断开启后命令检测要走环形缓冲**：ISR 会抢走 FIFO 里的字节，主循环再调 `uart_poll_in` 就读不到，`u`/`r`/`s` 全失灵；要改成 `ring_buf_get`。
11. **`uart_irq_update()` 返回 void**：不能放进 `while (uart_irq_update(dev) && ...)` 当条件，要单独调一行再判 `uart_irq_rx_ready`。

---

## 10. 后续计划

- [x] 接收改为中断 + 环形缓冲（`CONFIG_UART_INTERRUPT_DRIVEN` + `ring_buf`），去掉 printk 丢字节的时序窗口
- [x] 分块流式写入：256 B 一块边收边写，增量 CRC，去掉 32 KB 整包缓冲
- [ ] 传输层替换为 CAN（需 SN65HVD230 + USB-CAN），实现「上位机 → CAN → 设备写备份槽 → 请求切换 → 确认/回滚」的车载 OTA 链路
- [ ] 断点续传与重传：断线后从已写入偏移继续，而不是整包重来
- [ ] 升级失败注入测试（篡改镜像、交换中途断电），验证恢复能力

---

## 参考

- Zephyr Bootloader: <https://docs.zephyrproject.org/latest/develop/bootloader/index.html>
- MCUboot: <https://docs.mcuboot.com/>
- MCUboot swap-using-offset: <https://github.com/zephyrproject-rtos/mcuboot/blob/main/docs/design.md>
