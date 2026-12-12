# 连接态路标广播与自定义 GATT 事件服务

本文记录 CH592F 无线固件“浏览器读电量 + 自定义事件”改造的设计。

当前阶段实现 **D 方案（连接态路标广播）+ 单链路自定义 GATT 服务**。按键直通
事件由页面显式开启，不依赖宏，也不保存按键历史。

## 1. 为什么是单链路

BLE 外设与同一台 Windows 之间只有一条物理链路。Windows 把这条链路既用于
HID，也用于 GATT 客户端访问：

- 设备树中 `BTHLE\DEV_<addr>` 下同时挂着 `0x1812` HID 节点与 `0x180F` /
  `0x180A` / `0x1813` 服务节点；
- Chrome 的 Web Bluetooth 通过 WinRT `BluetoothLEDevice` 访问 GATT，复用的
  就是 Windows 已建立的那条 ACL。

实测（Windows 11 + 英特尔 BLE + Chrome 159）：Windows 保持 HID 连接时，
GATT 客户端仍可枚举 6 个服务并读取 `0x2A19`，20 次读取延迟
min 20 ms / median 20 ms / max 30 ms。

因此“浏览器读电量”不需要第二条连接。多连接只在“第二台主机”场景才必要，
本阶段不启用。

## 2. D 方案：连接态路标广播

### 2.1 问题

Chrome 的 `requestDevice()` 依赖主动扫描。设备处于连接状态时若停止广播，
用户在选择框里看不到设备，首次授权无法完成（已授权句柄可通过
`navigator.bluetooth.getDevices()` 复用，但刷新页面 / 换浏览器后仍需选择框）。

### 2.2 协议栈行为（反汇编 libCH59xBLE.a 确认）

1. 链路建立时，库自身会把 `gapRole_AdvEnabled` 清零，所以应用层必须显式
   重新使能广播，仅在 `hiddev.c` 里“不关广播”无效。
2. 重新使能时，库在 `GAPRole_PeripheralProcessEvent` 中比较
   `linkDB_PeripheralLinkNum()` 与从机连接上限（`ble+0x3c`）：
   - 未达上限 → 使用配置的广播类型（`ADV_IND`，可连接）；
   - 已达上限 → 强制改成 `GAP_ADTYPE_ADV_NONCONN_IND`（`0x03`）后广播。

也就是说，当 `PERIPHERAL_MAX_CONNECTION = 1` 且已有一条连接时，设备会
自动进入“**不可连接但可被扫描到**”的路标广播，这正是 D 方案需要的形态：

- Chrome 能在选择框看到设备（名称来自 advertising 数据）；
- 点击后附着到 Windows 已建立的链路；
- 其他主机尝试连接会被链路层拒绝（不会踢掉 HID 主机）。

### 2.3 实现要点

| 要点 | 实现 |
| :-- | :-- |
| 广播内容 | Flags + Appearance + **完整/缩短设备名**（名称必须在 advertising 数据里，因为 `NONCONN_IND` 不发送扫描响应） |
| 扫描响应 | 16-bit UUID（HID、Battery）+ **自定义服务 128-bit UUID** + 连接参数范围（空间不足时按优先级裁剪） |
| 广播间隔 | 断开后 30–50 ms；连接态 1 s（可经 Command 调整 200–5000 ms） |
| 广播时长 | 连接态不限时（`TGAP_LIM_ADV_TIMEOUT = 0`）；断开后恢复 60 s |
| 开关 | `BLE_HID_SetBeaconAdvertising()`；也可由 Command `SET_BEACON` 控制 |

### 2.4 连接状态机

```
         init
          │ GAPRole_PeripheralStartDevice
          ▼
     ADVERTISING (30-50ms, 60s 限时)
          │ GAP_LINK_ESTABLISHED
          ▼
  CONNECTED ──(beacon 使能)──► CONNECTED_ADV
     │                              │ (库自动选 NONCONN_IND)
     │ GAP_LINK_TERMINATED          │ GAP_LINK_TERMINATED
     ▼                              ▼
  WAITING                     ADVERTISING（库状态，AdvEnabled=0）
     │ auto_resume                  │ 应用层显式恢复一次
     └──────────────┬───────────────┘
                    ▼
           ADVERTISING (30-50ms, 60s 限时)
```

- `CONNECTED_ADV` 下仍可收到 GATT 读写与 HID 报告，HID 路径不受影响。
- 清理由 `GAP_LINK_TERMINATED_EVENT` 统一触发，不依赖新状态是 `WAITING`
  还是 `ADVERTISING`：停止安全/参数任务、清理事件队列与连接计数、复位路标标记。
- 广播恢复不能在 GAP 回调内立即执行。此时 `linkDB` 可能仍包含正在终止的链路，
  单连接协议栈会把 `ADV_IND` 降级成不可连接路标，表现为指示灯仍在闪但浏览器和
  Windows 都无法重连。应用层延后 100 ms，在链路计数清理后恢复普通可连接广播。
- 广播恢复失败会每 500 ms 重试；成功后 1.5 秒检查实际状态，未进入广播则主动
  关闭后重新调度恢复。
- BLE 状态回调只更新协议栈状态，RGB、存储与日志处理由 BLE TMOS 任务延后执行，
  避免在协议栈回调中运行应用逻辑。
- 断开后回落到普通可连接广播，恢复 60 s 限时。

### 2.5 功耗

连接参数为 10 ms 间隔、从机延迟 20，无数据时空口事件约 200 ms 一次。
1 s 间隔的路标广播每个事件约 3 ms，占空比约 0.3%，对整机功耗影响很小，
因此 LIGHT 期间也保持路标广播；DEEP 会先断链关机，符合既有行为。

## 3. 自定义 GATT 服务

### 3.1 UUID

| 用途 | UUID |
| :-- | :-- |
| Service | `7f3a0001-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Event（Notify） | `7f3a0002-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Command（Write） | `7f3a0003-6b2e-4c1d-9a8f-1e2d3c4b5a60` |
| Status（Read） | `7f3a0004-6b2e-4c1d-9a8f-1e2d3c4b5a60` |

ATT 与广播使用小端序（字符串末字节先发），集中定义在
`firmware/CH592F/ble/vendor/include/bk_gatt_config.h`。

### 3.2 权限

| 特征值 | 属性 | 权限 | 说明 |
| :-- | :-- | :-- | :-- |
| Event | Notify | CCCD 可读写（不要求加密） | 未加密连接即可订阅 |
| Command | Write / Write Without Response | `GATT_PERMIT_ENCRYPT_WRITE` + 回调内二次校验 `LINK_ENCRYPTED` | 必须已绑定/加密 |
| Status | Read | `GATT_PERMIT_READ` | 未加密可读，仅含状态计数 |

Event 特征值本身不可读（`GATT_PROP_NOTIFY`），避免被读取到历史事件。
按键流默认关闭，只有已加密连接的页面发送 `SET_KEY_EVENTS=1` 后才产生，并且
断链时立即关闭。服务不包含宏内容或输入历史。

### 3.3 Status 布局（30 字节，小端）

| 偏移 | 字段 | 说明 |
| :-- | :-- | :-- |
| 0 | `version` | 协议版本 `0x02` |
| 1 | `version_min` | 支持的最低版本 |
| 2 | `queue_depth` | 当前事件队列深度 |
| 3 | `queue_cap` | 队列容量（7） |
| 4–5 | `dropped` | 累计丢弃数 |
| 6–7 | `notify_fail` | 累计通知失败数 |
| 8 | `conn_count` | 当前连接数 |
| 9 | `max_conn` | 连接上限 |
| 10 | `rate_ms` | 事件最小间隔 |
| 11 | `flags` | 见下表 |
| 12–13 | `adv_interval` | 路标广播间隔（0.625 ms） |
| 14 | `fw_major` | 固件主版本 |
| 15 | `fw_minor` | 固件次版本 |
| 16 | `fw_patch` | 固件补丁版本 |
| 17 | `reserved` | 兼容旧版保留字节 |
| 18 | `last_disconnect_reason` | 最近一次 HCI/链路层断链原因 |
| 19 | `reset_status` | 本次启动时的 `R8_RESET_STATUS` 低 3 位 |
| 20 | `adv_restore_failures` | 广播恢复 API 失败次数 |
| 21 | `link_down_count` | 断链次数（8 位饱和） |
| 22–23 | `hid_tx_busy` | HID 通知返回 `blePending` 的次数 |
| 24–25 | `hid_tx_fail` | HID 通知其它失败次数 |
| 26–29 | `uptime_s` | 本次启动后的运行秒数 |

flags 位：

| 位 | 含义 |
| :-- | :-- |
| 0x01 | 正在广播 |
| 0x02 | 连接态路标（不可连接）广播 |
| 0x04 | 至少一条连接 |
| 0x08 | LIGHT 休眠中 |
| 0x10 | 有客户端订阅事件 |
| 0x20 | 通知发送队列非空 |
| 0x40 | 页面已开启物理按键事件流 |

页面兼容 18 字节的 v1 Status；v2 会额外显示断链原因与 HID 拥塞计数。
若再次出现“设备不重连”，重新上电并连接一次即可区分：

- `0x08`：连接监督超时，检查固件是否长时间阻塞协议栈；
- `0x13` / `0x16`：主机或设备主动断开；
- `0x3B`：主机不接受当前连接参数；
- `advFail > 0`：广播恢复 API 失败；
- `hidBusy` / `hidFail` 持续增长：HID 与自定义事件共同压满发送缓冲。

### 3.4 Command

| 命令 | 值 | 参数 | 说明 |
| :-- | :-- | :-- | :-- |
| `SET_ADV_INTERVAL` | `0x01` | `u16` 毫秒（200–5000） | 调整路标广播间隔 |
| `SET_BEACON` | `0x02` | `u8` 0/1 | 开关连接态路标广播 |
| `CLEAR_COUNTERS` | `0x03` | — | 清零 dropped / notify_fail |
| `SET_KEY_EVENTS` | `0x04` | `u8` 0/1 | 开关物理按键事件流；每次重连后需重新开启 |
| `EMIT_STATUS` | `0x10` | — | 立即推送一条 `DEVICE_STATUS` |

未知命令忽略并写日志，不返回错误（Write Without Response 本身无回执）。

### 3.5 事件包

固定包头 4 字节：

```
byte 0: 版本 = 0x02
byte 1: 事件类型
byte 2: 序列号 seq（8-bit 循环）
byte 3: 负载长度 len
byte 4..: 负载
```

多字节整数一律小端。

| 类型 | 值 | 负载 |
| :-- | :-- | :-- |
| `MACRO_TRIGGERED` | `0x01` | 预留，不由当前按键流产生 |
| `LAYER_CHANGED` | `0x02` | `u8 old_layer, u8 new_layer, u8 current` |
| `BATTERY_LOW` | `0x03` | `u8 level, u8 charge_state` |
| `CUSTOM_TEXT` | `0x04` | 预留 |
| `DEVICE_STATUS` | `0x05` | 12 字节，见下 |
| `KEY_EVENT` | `0x06` | 7 字节，见下 |
| `FRAGMENT` | `0x10` | 分片封装 |

`DEVICE_STATUS` 负载（12 字节）：`flags, conn_count, max_conn, battery,
charge, layer, queue_depth, reserved, u16 dropped, u16 notify_fail`。

`KEY_EVENT` 负载（7 字节）：

| 偏移 | 字段 | 说明 |
| --: | :-- | :-- |
| 0 | `key_id` | 普通/旋钮虚拟键索引；FN 为 `0x80 + id` |
| 1 | `state` | `0=按下`、`1=释放`、`2=FN 单击`、`3=FN 长按` |
| 2 | `action_type` | 当前层映射动作类型，FN 时为 FN 动作类型 |
| 3 | `modifier` | 动作修饰/层操作字段 |
| 4 | `param1` | 动作参数 1 |
| 5 | `param2` | 动作参数 2 |
| 6 | `layer` | 事件产生时的当前层 |

按键仍按原路径发送 HID。GATT 事件只做旁路观察，不等待通知完成，也不改变
HID 报告内容。事件流关闭、无订阅者或队列满时不会阻塞 HID。

### 3.6 分片

默认 MTU 23（`BLE_BUFF_MAX_LEN = 27`），单包最多 20 字节负载。原始包超过
`MTU-3` 时按下列格式切片，绝不截断：

```
byte 0:    0x01
byte 1:    0x10 (FRAGMENT)
byte 2:    seq（与原始包相同）
byte 3:    len = 5 + chunk_len
byte 4:    原始事件类型
byte 5..6: 原始包总长（含 4 字节头，小端）
byte 7:    分片序号（0 起）
byte 8:    分片总数
byte 9..:  分片数据
```

上层按 `(seq, 原始类型, 总长)` 重组。当前 `KEY_EVENT` 整包 11 字节，默认
MTU 下不会触发分片；分片路径保留给后续更大的用户事件。

## 4. 队列与流控

- 固定环形队列 8 槽（有效 7），每槽 36 字节，共 288 字节静态内存，无 malloc。
- 入队只在内存里写包并触发 TMOS 事件，不在 BLE 回调里发送或等待。
- 发送由 `BK_GATT` 任务串行执行，默认限速 1 包 / 20 ms。
- `blePending` / `bleMemAllocError` 用 TMOS 定时器重试，最多 3 次；超限计入
  `notify_fail` 与 `dropped`。
- 无订阅者时直接丢弃并计入 `dropped`，不缓存按键相关数据。
- 断链清空队列，避免陈旧事件在下次连接时补发。

HID 报告仍走 `0x1812`，与自定义服务在代码与句柄上完全隔离。

## 5. 休眠

| 场景 | 行为 |
| :-- | :-- |
| LIGHT | 保持连接与路标广播；事件队列为空或已在 LIGHT 时不额外阻止休眠 |
| 自动 DEEP | BLE 仍有活动连接时禁止；先进入 LIGHT 保持链路 |
| 离线/手工 DEEP | 无活动连接时执行断链 + Shutdown；按键唤醒 = 冷启动 |
| 事件在途 | `BK_GATT_ShouldBlockSleep()` 在队列非空时延迟进入 LIGHT，最多 2 s，超时后允许休眠并计数 |

DEEP 唤醒后设备重新广播。验证页会保留已授权设备句柄，并在 GATT 断开后每秒
重试连接，最长等待 90 秒；系统原生 HID 的重连仍由操作系统负责。

## 6. 资源

Release / 5KEY（WCH RISC-V GCC 12，`-Os`）：

| 区域 | 占用 | 上限/余量 |
| :-- | --: | --: |
| FLASH | **187,960 B** | 221,184 B，余 33,224 B（15.02%） |
| `.text` | 186,148 B | — |
| `.data` | 1,812 B | — |
| `.bss`（不含栈） | 11,216 B | — |
| `.stack` | 2,048 B | 固定预留 |
| RAM 合计 | **25,032 B** | 26,624 B，余 1,592 B（5.98%） |

`riscv-none-elf-size` 默认输出的 `.bss = 13,264 B` 已包含 2 KB `.stack`，计算
RAM 占用时不能再额外加一次栈。按链接符号，`_ebss` 到栈底仍有 1,592 B 空隙。

新增固定内存主要包括：事件队列 8×36 = 288 B、当前发送包 36 B、CCCD 表
16 B、GATT 属性/UUID/状态与广播缓冲。没有新增 `malloc`。当前余量可以容纳
本阶段服务；后续扩大用户事件负载前应先压缩事件槽或检查栈高水位。

## 7. 失败回退

| 失败 | 处理 |
| :-- | :-- |
| 服务注册失败 | 写日志，设备仍可正常 HID 打字；不启用事件 |
| `SetBeacon` 失败 | 清除 `beacon` 标记，Status 如实反映；HID 不受影响 |
| 订阅者消失 | 清队列，不消耗空口 |
| MTU 过小无法分片 | 丢弃该事件并计数，不静默截断 |
| Chrome 旧权限后端 | 刷新后需重新选择；选择框可见性依赖路标广播 |

## 8. 边界与后续

- 按键事件直通与宏解耦；当前不增加宏动作、宏语言或事件定义槽。
- `KEY_EVENT.key_id` 是当前固件的物理/虚拟键索引，不包含键帽文字。
- 页面刷新或 GATT 重连后必须重新发送 `SET_KEY_EVENTS=1`。
- `PERIPHERAL_MAX_CONNECTION = 2` 与 `BLE_SNV_NUM = 2`：仅在“第二台主机
  同时连接”成为刚需时启用，需把 `hiddev` 改为多句柄。

## 9. 验证状态

| 项 | 状态 |
| :-- | :-- |
| 5KEY / KNOB WCH Release 编译 | 已通过（[CI #48952300184](https://github.com/ZoftTy/BinaryKeyboard/actions/runs/48952300184)） |
| 同机 Chrome 复用 Windows 链路读 0x180F | 改造前已实测；本固件未上机 |
| 连接态路标广播可见性 | 已在上一版 D 固件实测 |
| `KEY_EVENT` 直通与 HID 并行 | **本版未上机** |
| BLE 连接时禁止自动 DEEP | **本版未上机** |
| FN1/FN2 在 HID 未就绪时可用 | **本版未上机** |
| GATT 断开后页面自动重连 | **本版未上机** |
| HID 打字 10 分钟回归 | **本版未上机** |
