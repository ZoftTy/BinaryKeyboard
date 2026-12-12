/********************************** (C) COPYRIGHT *******************************
 * File Name          : bk_gatt_config.h
 * Author             : MeowKJ
 * Version            : V1.0
 * Date               : 2026/12/12
 * Description        : BinaryKeyboard 厂商自定义 GATT 服务的集中定义
 *
 * 本文件集中定义自定义服务的 UUID、事件类型、命令码与 Status 布局。
 * 禁止在其他文件中散落 UUID / 事件类型魔数。
 *******************************************************************************/

#ifndef BK_GATT_CONFIG_H
#define BK_GATT_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

/* ==================== 协议版本 ==================== */

#define BK_GATT_PROTO_VERSION   0x02u  /* 当前事件包格式版本 */
#define BK_GATT_PROTO_MIN       0x01u  /* 支持的最低版本 */

/* ==================== 128-bit UUID ==================== */

/*
 * 服务:        7f3a0001-6b2e-4c1d-9a8f-1e2d3c4b5a60
 * Event:       7f3a0002-6b2e-4c1d-9a8f-1e2d3c4b5a60   (Notify)
 * Command:     7f3a0003-6b2e-4c1d-9a8f-1e2d3c4b5a60   (Write Without Response)
 * Status:      7f3a0004-6b2e-4c1d-9a8f-1e2d3c4b5a60   (Read)
 *
 * ATT 与广播中的 128-bit UUID 采用小端（字符串最后一个字节先发），
 * 因此数组内容为字符串字节的逆序。
 */

#define BK_GATT_UUID_BYTES(last, s15, s14, s13, s12, s11, s10, s9, s8, \
                           s7, s6, s5, s4, s3, s2, s1)                  \
    {last, s15, s14, s13, s12, s11, s10, s9, s8, s7, s6, s5, s4, s3, s2, s1}

/* 7f3a0001-6b2e-4c1d-9a8f-1e2d3c4b5a60 */
#define BK_GATT_UUID_SERVICE_INIT {                                         \
    0x60, 0x5A, 0x4B, 0x3C, 0x2D, 0x1E, 0x8F, 0x9A,                        \
    0x1D, 0x4C, 0x2E, 0x6B, 0x01, 0x00, 0x3A, 0x7F }

/* 7f3a0002-6b2e-4c1d-9a8f-1e2d3c4b5a60 */
#define BK_GATT_UUID_EVENT_INIT {                                           \
    0x60, 0x5A, 0x4B, 0x3C, 0x2D, 0x1E, 0x8F, 0x9A,                        \
    0x1D, 0x4C, 0x2E, 0x6B, 0x02, 0x00, 0x3A, 0x7F }

/* 7f3a0003-6b2e-4c1d-9a8f-1e2d3c4b5a60 */
#define BK_GATT_UUID_COMMAND_INIT {                                         \
    0x60, 0x5A, 0x4B, 0x3C, 0x2D, 0x1E, 0x8F, 0x9A,                        \
    0x1D, 0x4C, 0x2E, 0x6B, 0x03, 0x00, 0x3A, 0x7F }

/* 7f3a0004-6b2e-4c1d-9a8f-1e2d3c4b5a60 */
#define BK_GATT_UUID_STATUS_INIT {                                          \
    0x60, 0x5A, 0x4B, 0x3C, 0x2D, 0x1E, 0x8F, 0x9A,                        \
    0x1D, 0x4C, 0x2E, 0x6B, 0x04, 0x00, 0x3A, 0x7F }

/* ==================== 事件包 ==================== */

/*
 * 固定包头（4 字节）:
 *   byte 0: 版本 = BK_GATT_PROTO_VERSION
 *   byte 1: 事件类型 (bk_event_type_t)
 *   byte 2: 序列号 seq，8-bit 循环
 *   byte 3: 负载长度 len
 *   byte 4..: 负载
 *
 * 所有多字节整数均为小端。
 */

#define BK_EVT_HDR_SIZE        4u
#define BK_EVT_MAX_PAYLOAD     32u
#define BK_EVT_MAX_PACKET      (BK_EVT_HDR_SIZE + BK_EVT_MAX_PAYLOAD)

typedef enum
{
    BK_EVT_MACRO_TRIGGERED = 0x01, /* 预留：宏触发（当前不产生） */
    BK_EVT_LAYER_CHANGED   = 0x02, /* 层切换 */
    BK_EVT_BATTERY_LOW     = 0x03, /* 电量低 */
    BK_EVT_CUSTOM_TEXT     = 0x04, /* 预留：用户显式配置的文本 */
    BK_EVT_DEVICE_STATUS   = 0x05, /* 设备状态快照 */
    BK_EVT_KEY_EVENT       = 0x06, /* 已启用的物理按键事件流 */
    BK_EVT_FRAGMENT        = 0x10, /* 分片：负载超出单包容量时使用 */
} bk_event_type_t;

/* KEY_EVENT 负载：仅在页面显式开启后产生，不保存输入历史。 */
typedef enum
{
    BK_KEY_EVT_PRESS    = 0x00,
    BK_KEY_EVT_RELEASE  = 0x01,
    BK_KEY_EVT_FN_CLICK = 0x02,
    BK_KEY_EVT_FN_LONG  = 0x03,
} bk_key_event_state_t;

#define BK_KEY_EVENT_FN_ID_BASE 0x80u

typedef struct __attribute__((packed))
{
    uint8_t key_id;      /* K1..Kn / 旋钮虚拟键；FN 为 0x80 + id */
    uint8_t state;       /* bk_key_event_state_t */
    uint8_t action_type; /* kbd_action_t.type 或 kbd_fn_action_t */
    uint8_t modifier;
    uint8_t param1;
    uint8_t param2;
    uint8_t layer;
} bk_key_event_payload_t;

/*
 * 分片包（当原始包超过 MTU-3 时，把原始包切成多个通知发送）:
 *   byte 0:    版本 = BK_GATT_PROTO_VERSION
 *   byte 1:    0x10 (BK_EVT_FRAGMENT)
 *   byte 2:    序列号 seq（与原始包相同）
 *   byte 3:    len = 5 + chunk_len
 *   byte 4:    原始事件类型
 *   byte 5..6: 原始包总长（小端，含 4 字节包头）
 *   byte 7:    分片序号（0 起）
 *   byte 8:    分片总数
 *   byte 9..:  分片数据
 *
 * 上层按 (seq, 原始事件类型, 原始包总长) 重组；不会静默截断。
 */
#define BK_FRAG_PAYLOAD_HDR    5u  /* 包头之后、分片数据之前的字节数 */
#define BK_FRAG_HDR_SIZE       9u  /* 包头 + 分片头，即分片数据起点 */

/* DEVICE_STATUS 负载（12 字节） */
typedef struct __attribute__((packed))
{
    uint8_t  flags;       /* bk_status_flag_t */
    uint8_t  conn_count;
    uint8_t  max_conn;
    uint8_t  battery;     /* 0-100 */
    uint8_t  charge;      /* kbd_charge_state_t */
    uint8_t  layer;       /* 当前层 */
    uint8_t  queue_depth;
    uint8_t  reserved;
    uint16_t dropped;     /* 小端 */
    uint16_t notify_fail; /* 小端 */
} bk_device_status_payload_t;

/* Status 特性（只读，BK_STATUS_SIZE 字节） */
typedef struct __attribute__((packed))
{
    uint8_t  version;      /* BK_GATT_PROTO_VERSION */
    uint8_t  version_min;  /* BK_GATT_PROTO_MIN */
    uint8_t  queue_depth;
    uint8_t  queue_cap;
    uint16_t dropped;      /* 小端 */
    uint16_t notify_fail;  /* 小端 */
    uint8_t  conn_count;
    uint8_t  max_conn;
    uint8_t  rate_ms;      /* 事件最小间隔 */
    uint8_t  flags;        /* bk_status_flag_t */
    uint16_t adv_interval; /* 路标广播间隔，单位 0.625ms，小端 */
    uint8_t  fw_major;
    uint8_t  fw_minor;
    uint8_t  fw_patch;
    uint8_t  reserved;               /* v1 compatibility byte */
    uint8_t  last_disconnect_reason; /* HCI/LL termination reason */
    uint8_t  reset_status;           /* R8_RESET_STATUS low bits at boot */
    uint8_t  adv_restore_failures;   /* 广播恢复 API 失败次数 */
    uint8_t  link_down_count;        /* 断链次数，8-bit 饱和 */
    uint16_t hid_tx_busy;            /* HID 通知遇到 blePending 的次数 */
    uint16_t hid_tx_fail;            /* HID 通知其它失败次数 */
    uint32_t uptime_s;               /* 本次启动后的运行秒数 */
} bk_status_t;

#define BK_STATUS_SIZE  ((uint8_t)sizeof(bk_status_t))

/* 协议布局与浏览器端固定偏移一一对应，编译期阻止结构体意外增宽。 */
typedef char bk_status_layout_must_be_30[(sizeof(bk_status_t) == 30u) ? 1 : -1];
typedef char bk_device_status_layout_must_be_12[
    (sizeof(bk_device_status_payload_t) == 12u) ? 1 : -1];
typedef char bk_key_event_layout_must_be_7[
    (sizeof(bk_key_event_payload_t) == 7u) ? 1 : -1];

/* Status / DEVICE_STATUS 的 flags 位定义 */
typedef enum
{
    BK_STATUS_FLAG_ADV_ENABLED     = 0x01, /* 当前正在广播 */
    BK_STATUS_FLAG_BEACON          = 0x02, /* 处于连接态路标（不可连接）广播 */
    BK_STATUS_FLAG_CONNECTED       = 0x04, /* 至少有一条活动连接 */
    BK_STATUS_FLAG_LIGHT_SLEEP     = 0x08, /* LIGHT 休眠中 */
    BK_STATUS_FLAG_EVENT_CCCD      = 0x10, /* 有客户端订阅了事件 */
    BK_STATUS_FLAG_GATT_TX_BUSY    = 0x20, /* 事件发送队列非空 */
    BK_STATUS_FLAG_KEY_EVENT_STREAM = 0x40, /* 物理按键事件流已开启 */
} bk_status_flag_t;

/* ==================== Command ==================== */

typedef enum
{
    BK_CMD_SET_ADV_INTERVAL = 0x01, /* u16 ms（200-5000），设置路标广播间隔 */
    BK_CMD_SET_BEACON       = 0x02, /* u8 0/1，启用或停止连接态路标广播 */
    BK_CMD_CLEAR_COUNTERS   = 0x03, /* 无参数，清零 dropped / notify_fail */
    BK_CMD_SET_KEY_EVENTS   = 0x04, /* u8 0/1，启用或停止物理按键事件流 */
    BK_CMD_EMIT_STATUS      = 0x10, /* 无参数，立即推送一条 DEVICE_STATUS */
} bk_command_t;

#define BK_CMD_MIN_ADV_MS   200u
#define BK_CMD_MAX_ADV_MS   5000u

/* ==================== 队列与流控 ==================== */

#define BK_EVT_QUEUE_SIZE       8u  /* 固定环形队列深度，无动态内存 */
#define BK_EVT_RATE_LIMIT_MS    20u /* 默认最小发送间隔 */
#define BK_EVT_RETRY_MS         20u /* blePending 后的重试间隔 */
#define BK_EVT_MAX_RETRY        3u  /* 单条事件最大重试次数 */

/* 事件队列阻塞休眠的最长时间；超过后允许休眠并计入 dropped */
#define BK_EVT_SLEEP_BLOCK_MS   2000u

/* 连接态路标广播的默认间隔（0.625ms 单位）：1600 = 1s */
#define BK_ADV_BEACON_INT_DEFAULT  1600u

/* 路标间隔的允许范围（0.625ms 单位）：320 = 200ms，8000 = 5s */
#define BK_ADV_BEACON_INT_MIN      320u
#define BK_ADV_BEACON_INT_MAX      8000u

#ifdef __cplusplus
}
#endif

#endif /* BK_GATT_CONFIG_H */
