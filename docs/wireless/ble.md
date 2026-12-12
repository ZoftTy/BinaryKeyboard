# 低功耗蓝牙 (BLE)

BinaryKeyboard 无线版基于 CH592F 的 BLE5.4 协议栈，实现 HID over GATT，支持标准 HID 设备配对与使用。

## 概览

| 项目 | 说明 |
| :--- | :--- |
| 芯片 | CH592F (RISC-V, BLE5.4) |
| 角色 | 外设 (Peripheral) |
| 连接数 | 单连接（连接态仍保持“路标广播”，见下） |
| 设备名称 | `BinaryKeyboard5KEY` / `BinaryKeyboardKNOB` |

## GATT 服务列表

| 服务 UUID | 名称 | 说明 |
| :-------- | :--- | :--- |
| 0x1800 | GAP | 通用访问，设备名、外观等 |
| 0x1801 | GATT | 通用属性，服务变更等 |
| 0x180A | Device Information | 设备信息（型号、厂商、固件版本等） |
| 0x180F | Battery Service | 电池电量 |
| 0x1812 | HID | 键盘、鼠标、多媒体输入 |
| 0x1813 | Scan Parameters | 扫描参数（主机写、从机通知） |
| 7f3a0001-6b2e-4c1d-9a8f-1e2d3c4b5a60 | 厂商自定义 | 事件通知 / 命令 / 状态 |

---

## HID 服务 (0x1812)

### 特性列表

| 特性 | UUID | 方向 | 说明 |
| :--- | :--- | :--- | :--- |
| HID Information | 0x2A4A | 读 | bcdHID、Country、Flags |
| Report Map | 0x2A4B | 读 | HID 报告描述符 |
| HID Control Point | 0x2A4C | 写无响应 | Suspend/Exit Suspend |
| Report | 0x2A4D | 读/写/通知 | 复合报告（键盘/鼠标/多媒体等） |
| Protocol Mode | 0x2A4E | 读/写 | Boot/Report 模式 |
| Boot Keyboard Input | 0x2A22 | 通知 | Boot 键盘输入 |
| Boot Keyboard Output | 0x2A32 | 读/写 | Boot 键盘 LED |
| Boot Mouse Input | 0x2A33 | 通知 | Boot 鼠标输入 |

### HID 报告 ID

| Report ID | 用途 | 方向 | 大小 |
| :-------- | :--- | :--- | :--- |
| 0 | 键盘输入 | 设备→主机 | 8B |
| 0 | LED 输出 | 主机→设备 | 1B |
| 1 | 鼠标输入 | 设备→主机 | 4B |
| 2 | 多媒体输入 | 设备→主机 | 2B |
| 4 | 电池电量 (HID Report Ref) | 设备→主机 | 1B |

键盘、鼠标、多媒体报告与 USB HID 格式一致，详见 [HID 通讯协议](./hid.md)。

固件使用 **Report Protocol Mode**。主机通过 Protocol Mode 特性选择 Report 模式，再通过 Report 特性读写各 Report ID 对应数据。

---

## Device Information (0x180A)

| 特性 | UUID | 说明 |
| :--- | :--- | :--- |
| System ID | 0x2A23 | 系统标识 |
| Model Number | 0x2A24 | 型号字符串 |
| Serial Number | 0x2A25 | 序列号 |
| Firmware Revision | 0x2A26 | 固件版本 |
| Hardware Revision | 0x2A27 | 硬件版本 |
| Software Revision | 0x2A28 | 软件版本 |
| Manufacturer Name | 0x2A29 | 厂商名称 |
| PnP ID | 0x2A50 | PnP 标识 |

---

## Battery Service (0x180F)

| 特性 | UUID | 方向 | 说明 |
| :--- | :--- | :--- | :--- |
| Battery Level | 0x2A19 | 读/通知 | 电量百分比 (0–100) |

主机可订阅 Battery Level 通知以获取电量更新。

---

## Scan Parameters (0x1813)

| 特性 | UUID | 方向 | 说明 |
| :--- | :--- | :--- | :--- |
| Scan Interval Window | 0x2A4F | 写 | 主机写入扫描间隔/窗口 |
| Scan Parameter Refresh | 0x2A31 | 通知 | 从机通知刷新请求 |

用于主机控制从机广播参数，符合 BLE 规范。

---

## 配对与绑定

| 配置项 | 值 | 说明 |
| :----- | :--- | :--- |
| Pairing Mode | Wait For Req | 等待主机发起配对 |
| Bonding | 启用 | 保存绑定信息 |
| MITM | 禁用 | 无中间人保护 |
| IO Capabilities | NoInputNoOutput | 无显示/输入能力（默认 Just Works） |

绑定信息存储在 DataFlash 的 BLE SNV 保留扇区。当前编译参数下 SNV 从偏移 `0x7000` 开始，占用 256B，但底层按 4KB 扇区擦除，因此 `0x7000`～`0x7FFF` 都不能与应用数据复用。详见 [DataFlash 布局](./dataflash.md#ble-snv)。

固件启用绑定记录，但同一时刻只支持一个活动连接（SNV 只有 1 个 bond 槽）。在 BLE 模式长按 `FN2` 会清除全部绑定并重启；主机端也要删除旧设备后重新配对。

部分 Windows 电脑是“蓝牙适配器 → HID 主机”单条链路。浏览器（Chrome / Edge）的 Web Bluetooth 通过系统蓝牙栈访问这条链路上的 GATT，因此不需要第二条连接即可读取 `0x180F` 电量。详见 [连接态路标广播](./multi-connection-and-gatt-events.md)。

---

## 厂商自定义服务（事件）

| 项 | 值 |
| :-- | :-- |
| Service | `7f3a0001-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Event（Notify） | `7f3a0002-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Command（Write） | `7f3a0003-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Status（Read） | `7f3a0004-6b2e-4c1d-9a8f-1e2d3c4b5a60` |

### 事件包

固定 4 字节包头，多字节整数小端：

| 字节 | 含义 |
| :-- | :-- |
| 0 | 版本 `0x01` |
| 1 | 事件类型 |
| 2 | 序列号 seq（8-bit 循环） |
| 3 | 负载长度 |
| 4.. | 负载 |

| 类型 | 值 | 负载 |
| :-- | :-- | :-- |
| `MACRO_TRIGGERED` | `0x01` | 预留 |
| `LAYER_CHANGED` | `0x02` | `u8 old, u8 new, u8 current` |
| `BATTERY_LOW` | `0x03` | `u8 level, u8 charge_state` |
| `CUSTOM_TEXT` | `0x04` | 预留 |
| `DEVICE_STATUS` | `0x05` | 12 字节状态快照 |
| `KEY_EVENT` | `0x06` | 7 字节：键索引、边沿、动作、当前层 |
| `FRAGMENT` | `0x10` | 原始包超过 `MTU-3` 时的分片封装 |

### 权限

| 特征值 | 权限 |
| :-- | :-- |
| Event | 可订阅；未加密连接即可订阅 |
| Command | 写；要求已加密/绑定连接 |
| Status | 只读；未加密可读，仅含状态计数 |

按键事件流默认关闭。页面订阅 Event 后发送 Command `0x04 0x01` 才会在正常
HID 输入之外旁路发送 `KEY_EVENT`；断链后自动关闭，不保存输入历史。服务不
包含宏内容。

---

## 广播与连接参数

### 广播

| 参数 | 未连接 | 已连接（路标） | 单位 |
| :--- | :--- | :--- | :--- |
| 广播间隔 | 48–80 | 1600（1s） | 0.625ms |
| 广播超时 | 60 秒 | 不限时 | — |
| 广播类型 | `ADV_IND` | `ADV_IND` 请求，库在连接数达上限时降级为 `ADV_NONCONN_IND` | — |
| 广播内容 | Flags、Appearance、设备名 | 同左 | — |
| 扫描响应 | 16-bit UUID、自定义 128-bit UUID、连接参数 | 不发送（不可连接广播） | — |

设备名必须放在 advertising 数据里：连接态路标广播没有扫描响应。

### 路标广播（D 方案）

链路建立后，固件会重新使能广播并切换到 1 s 低占空比。由于固件仍是单连接，
协议栈发现从机连接数已达上限，会把这次广播自动降级为不可连接广播：

- Windows 的 HID 连接完全不受影响；
- Chrome 扫描时能看到设备名称，点击后附着到同一条链路读取电量 / 订阅事件；
- 其他主机尝试连接会被链路拒绝，不会踢掉当前 HID 主机。

可用自定义服务的 Command `0x01` / `0x02` 调整间隔或关闭。

### 连接

| 参数 | 值 | 单位 |
| :--- | :--- | :--- |
| 连接间隔 | 8 | 1.25ms → 10ms |
| 从机延迟 | 20 | 连接事件 |
| 监督超时 | 800 | 10ms → 8s |

---

## BLE 协议栈配置 (ble_config.h)

| 配置项 | 默认值 | 说明 |
| :----- | :----- | :--- |
| BLE_SNV | TRUE | 启用 SNV 存储绑定 |
| BLE_SNV_ADDR | 0x77000 - FLASH_ROM_MAX_SIZE | 当前编译参数下为 DataFlash 偏移 0x7000 |
| BLE_SNV_BLOCK | 256 | SNV 块大小 |
| BLE_SNV_NUM | 1 | SNV 块数量 |
| BLE_BUFF_MAX_LEN | 27 | 单包最大长度 (ATT_MTU=23) |
| BLE_TX_NUM_EVENT | 1 | 单连接事件最多发包数 |
| PERIPHERAL_MAX_CONNECTION | 1 | 从机最大连接数 |

---

## 低功耗与唤醒

| 配置项 | 值 | 说明 |
| :----- | :--- | :--- |
| LIGHT 默认超时 | 1 分钟 | 以 DataFlash / Studio 配置为准，0=禁用 |
| DEEP 默认延时 | LIGHT 后 1 分钟 | 仅在 BLE 无活动连接时允许自动 DEEP |
| 按键唤醒 | 启用 | 按键可唤醒休眠 |
| USB 唤醒 | 启用 | USB 插入可唤醒 |

USB 已完成枚举、检测到充电或 BLE 仍有活动连接时不会进入自动 DEEP。BLE
连接空闲时仍可进入 LIGHT 保持链路。具体用户行为见
[无线款使用手册](./manual.md)，实现见 `kbd_mode.c` 和 DataFlash 中的
system 配置。

---

## 相关文档

- [HID 通讯协议](./hid.md) - 报告格式与配置命令
- [DataFlash 布局](./dataflash.md) - SNV 区与 BLE 存储
- [TMOS 调度](./tmos.md) - 任务/事件/消息与定时处理
- [固件开发](./dev.md) - 编译与调试
