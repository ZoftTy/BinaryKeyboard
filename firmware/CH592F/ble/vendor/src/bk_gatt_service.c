/********************************** (C) COPYRIGHT *******************************
 * File Name          : bk_gatt_service.c
 * Author             : MeowKJ
 * Version            : V1.0
 * Date               : 2026/12/12
 * Description        : 厂商自定义 GATT 事件服务实现
 *
 * 设计要点:
 * - 固定环形队列，无动态内存
 * - 事件入队只写内存并触发 TMOS 事件，不在 BLE 回调里发送或忙等
 * - 发送由本任务串行完成，按 BK_EVT_RATE_LIMIT_MS 限速
 * - blePending / bleMemAllocError 在 TMOS 任务里重试，超过次数计入 notify_fail
 * - HID 报告走 0x1812，本服务只承载用户显式配置的事件，两者物理隔离
 *******************************************************************************/

#include "ble_config.h"
#include "bk_gatt_service.h"
#include "debug.h"
#include "kbd_battery.h"
#include "kbd_storage.h"
#include "kbd_types.h"
#include <string.h>

#define TAG "GATT"

/* ==================== TMOS 事件 ==================== */

#define BK_GATT_EVT_TX           0x0001
#define BK_GATT_EVT_RETRY        0x0002

/* ==================== 全局变量 ==================== */

static tmosTaskID s_taskId = TASK_NO_TASK;
static const bk_adv_control_t *s_advCtl = NULL;

/* ==================== 128-bit UUID ==================== */

static const uint8_t s_uuidService[ATT_UUID_SIZE] = BK_GATT_UUID_SERVICE_INIT;
static const uint8_t s_uuidEvent[ATT_UUID_SIZE]   = BK_GATT_UUID_EVENT_INIT;
static const uint8_t s_uuidCommand[ATT_UUID_SIZE] = BK_GATT_UUID_COMMAND_INIT;
static const uint8_t s_uuidStatus[ATT_UUID_SIZE]  = BK_GATT_UUID_STATUS_INIT;

static const gattAttrType_t s_serviceType = {ATT_UUID_SIZE, s_uuidService};

/* ==================== 属性变量 ==================== */

static uint8_t s_eventProps   = GATT_PROP_NOTIFY;
static uint8_t s_eventValue;  /* 占位：事件值仅通过通知下发 */
static gattCharCfg_t s_eventCharCfg[GATT_MAX_NUM_CONN];

static uint8_t s_commandProps = GATT_PROP_WRITE_NO_RSP;
static uint8_t s_commandValue;

static uint8_t s_statusProps  = GATT_PROP_READ;
static uint8_t s_statusValue; /* 占位：实际内容由读回调填充 */

/* ==================== 属性表 ==================== */

static gattAttribute_t s_attrTbl[] = {
    /* Service */
    {{ATT_BT_UUID_SIZE, primaryServiceUUID}, GATT_PERMIT_READ, 0,
     (uint8_t *)&s_serviceType},

    /* Event 声明 */
    {{ATT_BT_UUID_SIZE, characterUUID}, GATT_PERMIT_READ, 0, &s_eventProps},
    /* Event 值：Notify，允许未加密订阅（FR-8） */
    {{ATT_UUID_SIZE, s_uuidEvent}, 0, 0, &s_eventValue},
    /* Event CCCD */
    {{ATT_BT_UUID_SIZE, clientCharCfgUUID}, GATT_PERMIT_READ | GATT_PERMIT_WRITE,
     0, (uint8_t *)s_eventCharCfg},

    /* Command 声明 */
    {{ATT_BT_UUID_SIZE, characterUUID}, GATT_PERMIT_READ, 0, &s_commandProps},
    /* Command 值：写操作必须已加密/绑定（FR-8） */
    {{ATT_UUID_SIZE, s_uuidCommand}, GATT_PERMIT_ENCRYPT_WRITE, 0,
     &s_commandValue},

    /* Status 声明 */
    {{ATT_BT_UUID_SIZE, characterUUID}, GATT_PERMIT_READ, 0, &s_statusProps},
    /* Status 值：只读，未加密可读（FR-8） */
    {{ATT_UUID_SIZE, s_uuidStatus}, GATT_PERMIT_READ, 0, &s_statusValue},
};

enum
{
    BK_ATTR_SERVICE_IDX = 0,
    BK_ATTR_EVENT_DECL_IDX,
    BK_ATTR_EVENT_IDX,
    BK_ATTR_EVENT_CCCD_IDX,
    BK_ATTR_COMMAND_DECL_IDX,
    BK_ATTR_COMMAND_IDX,
    BK_ATTR_STATUS_DECL_IDX,
    BK_ATTR_STATUS_IDX,
};

/* ==================== 运行时状态 ==================== */

typedef struct
{
    uint8_t len;                     /* 已编码包长度（含 4 字节包头） */
    uint8_t data[BK_EVT_MAX_PACKET]; /* 已编码包 */
} bk_evt_slot_t;

static bk_evt_slot_t s_queue[BK_EVT_QUEUE_SIZE];
static volatile uint8_t s_qHead = 0;
static volatile uint8_t s_qTail = 0;
static uint8_t s_seq = 0;

static uint16_t s_connHandle = GAP_CONNHANDLE_INIT;
static uint8_t  s_connCount = 0;
static uint8_t  s_maxConn = 1;

static bool s_advEnabled = false;
static bool s_advBeacon = false;
static uint16_t s_advInterval625 = BK_ADV_BEACON_INT_DEFAULT;
static bool s_lightSleep = false;
static bool s_keyEventStreamEnabled = false;

static uint16_t s_dropped = 0;
static uint16_t s_notifyFail = 0;
static uint8_t  s_rateMs = BK_EVT_RATE_LIMIT_MS;
static uint8_t  s_lastDisconnectReason = 0;
static uint8_t  s_resetStatus = 0;
static uint8_t  s_advRestoreFailures = 0;
static uint8_t  s_linkDownCount = 0;
static uint16_t s_hidTxBusy = 0;
static uint16_t s_hidTxFail = 0;

/* 发送状态 */
static bool s_txBusy = false;
static uint8_t s_retry = 0;
static uint8_t s_curLen = 0;
static uint8_t s_curPacket[BK_EVT_MAX_PACKET];
static uint16_t s_fragOffset = 0;  /* 已发送的原始包字节数 */
static uint32_t s_lastTxClock = 0;

/* 休眠门控：首条待发事件的时间戳，避免队列长期阻塞休眠 */
static uint32_t s_pendingSince = 0;

/* ==================== 私有函数声明 ==================== */

static bStatus_t BK_GATT_ReadAttrCB(uint16_t connHandle, gattAttribute_t *pAttr,
                                    uint8_t *pValue, uint16_t *pLen,
                                    uint16_t offset, uint16_t maxLen,
                                    uint8_t method);
static bStatus_t BK_GATT_WriteAttrCB(uint16_t connHandle, gattAttribute_t *pAttr,
                                     uint8_t *pValue, uint16_t len,
                                     uint16_t offset, uint8_t method);
static void BK_GATT_BuildStatus(bk_status_t *status);
static bool BK_GATT_QueueEmpty(void);
static bool BK_GATT_QueueFull(void);
static void BK_GATT_Kick(void);
static void BK_GATT_ScheduleTx(uint32_t delayMs);
static void BK_GATT_SendNext(void);
static void BK_GATT_SendOne(uint16_t mtu);
static void BK_GATT_HandleCommand(const uint8_t *pValue, uint16_t len);

static gattServiceCBs_t s_serviceCBs = {
    BK_GATT_ReadAttrCB,
    BK_GATT_WriteAttrCB,
    NULL
};

/* ==================== 队列 ==================== */

static bool BK_GATT_QueueEmpty(void)
{
    return s_qHead == s_qTail;
}

static bool BK_GATT_QueueFull(void)
{
    return (uint8_t)((s_qHead + 1u) & (BK_EVT_QUEUE_SIZE - 1u)) == s_qTail;
}

static uint32_t BK_GATT_NowMs(void)
{
    /*
     * TMOS 系统时钟单位为 625us，换算成毫秒即 *5/8。
     * 先除后乘，避免 32 位计数在高位时 *5 溢出。
     */
    uint32_t ticks = TMOS_GetSystemClock();

    return (uint32_t)((ticks / 8u) * 5u + (ticks % 8u) * 5u / 8u);
}

/* ==================== 状态快照 ==================== */

static void BK_GATT_BuildStatus(bk_status_t *status)
{
    uint8_t flags = 0;

    if (s_advEnabled) {
        flags |= BK_STATUS_FLAG_ADV_ENABLED;
    }
    if (s_advBeacon) {
        flags |= BK_STATUS_FLAG_BEACON;
    }
    if (s_connCount > 0u) {
        flags |= BK_STATUS_FLAG_CONNECTED;
    }
    if (s_lightSleep) {
        flags |= BK_STATUS_FLAG_LIGHT_SLEEP;
    }
    if (BK_GATT_IsSubscribed()) {
        flags |= BK_STATUS_FLAG_EVENT_CCCD;
    }
    if (BK_GATT_IsTxBusy()) {
        flags |= BK_STATUS_FLAG_GATT_TX_BUSY;
    }
    if (s_keyEventStreamEnabled) {
        flags |= BK_STATUS_FLAG_KEY_EVENT_STREAM;
    }

    memset(status, 0, sizeof(*status));
    status->version = BK_GATT_PROTO_VERSION;
    status->version_min = BK_GATT_PROTO_MIN;
    status->queue_depth = BK_GATT_GetQueueDepth();
    status->queue_cap = BK_EVT_QUEUE_SIZE - 1u;
    status->dropped = s_dropped;
    status->notify_fail = s_notifyFail;
    status->conn_count = s_connCount;
    status->max_conn = s_maxConn;
    status->rate_ms = s_rateMs;
    status->flags = flags;
    status->adv_interval = s_advInterval625;
    status->fw_major = KBD_VERSION_MAJOR;
    status->fw_minor = KBD_VERSION_MINOR;
    status->fw_patch = KBD_VERSION_PATCH;
    status->last_disconnect_reason = s_lastDisconnectReason;
    status->reset_status = s_resetStatus;
    status->adv_restore_failures = s_advRestoreFailures;
    status->link_down_count = s_linkDownCount;
    status->hid_tx_busy = s_hidTxBusy;
    status->hid_tx_fail = s_hidTxFail;
    status->uptime_s = BK_GATT_NowMs() / 1000u;
}

/* ==================== 服务注册 ==================== */

void BK_GATT_Init(const bk_adv_control_t *advCtl)
{
    bStatus_t status;

    s_advCtl = advCtl;
    s_qHead = 0;
    s_qTail = 0;
    s_seq = 0;
    s_connHandle = GAP_CONNHANDLE_INIT;
    s_connCount = 0;
    s_txBusy = false;
    s_retry = 0;
    s_dropped = 0;
    s_notifyFail = 0;
    s_pendingSince = 0;
    s_keyEventStreamEnabled = false;

    s_taskId = TMOS_ProcessEventRegister(BK_GATT_ProcessEvent);
    if (s_taskId == TASK_NO_TASK) {
        LOG_W(TAG, "Task register failed");
        return;
    }

    GATTServApp_InitCharCfg(INVALID_CONNHANDLE, s_eventCharCfg);

    status = GATTServApp_RegisterService(s_attrTbl, GATT_NUM_ATTRS(s_attrTbl),
                                         GATT_MAX_ENCRYPT_KEY_SIZE,
                                         &s_serviceCBs);
    if (status != SUCCESS) {
        LOG_W(TAG, "Service register failed: %02X", status);
        return;
    }

    LOG_I(TAG, "Vendor service ready");
}

/* ==================== 属性回调 ==================== */

static bStatus_t BK_GATT_ReadAttrCB(uint16_t connHandle, gattAttribute_t *pAttr,
                                    uint8_t *pValue, uint16_t *pLen,
                                    uint16_t offset, uint16_t maxLen,
                                    uint8_t method)
{
    uint8_t status;

    if (offset > 0u) {
        return ATT_ERR_ATTR_NOT_LONG;
    }

    /* 对比 128-bit UUID 判断是哪个特征值 */
    if (ATT_CompareUUID(s_uuidStatus, ATT_UUID_SIZE, pAttr->type.uuid,
                        pAttr->type.len)) {
        bk_status_t snapshot;
        uint16_t copyLen;

        BK_GATT_BuildStatus(&snapshot);
        copyLen = (uint16_t)sizeof(snapshot);
        if (copyLen > maxLen) {
            copyLen = maxLen;
        }
        memcpy(pValue, &snapshot, copyLen);
        *pLen = copyLen;
        return SUCCESS;
    }

    if (ATT_CompareUUID(s_uuidEvent, ATT_UUID_SIZE, pAttr->type.uuid,
                        pAttr->type.len)) {
        /* 事件特征值没有可读内容，返回 0 长度避免泄露历史 */
        *pLen = 0;
        return SUCCESS;
    }

    if (ATT_CompareUUID(s_uuidCommand, ATT_UUID_SIZE, pAttr->type.uuid,
                        pAttr->type.len)) {
        *pLen = 0;
        return SUCCESS;
    }

    status = ATT_ERR_ATTR_NOT_FOUND;
    return status;
}

static bStatus_t BK_GATT_WriteAttrCB(uint16_t connHandle, gattAttribute_t *pAttr,
                                     uint8_t *pValue, uint16_t len,
                                     uint16_t offset, uint8_t method)
{
    uint16_t uuid;

    uuid = BUILD_UINT16(pAttr->type.uuid[0], pAttr->type.uuid[1]);

    if (offset > 0u) {
        return ATT_ERR_ATTR_NOT_LONG;
    }

    if (uuid == GATT_CLIENT_CHAR_CFG_UUID) {
        bStatus_t status = GATTServApp_ProcessCCCWriteReq(
            connHandle, pAttr, pValue, len, offset, GATT_CLIENT_CFG_NOTIFY);

        if (status == SUCCESS) {
            LOG_I(TAG, "Event CCCD=%04X",
                  BUILD_UINT16(pValue[0], pValue[1]));
            /* 订阅后立即补一条状态，便于页面确认链路可用 */
            if (BUILD_UINT16(pValue[0], pValue[1]) & GATT_CLIENT_CFG_NOTIFY) {
                (void)BK_GATT_EmitDeviceStatus();
            }
        }
        return status;
    }

    if (ATT_CompareUUID(s_uuidCommand, ATT_UUID_SIZE, pAttr->type.uuid,
                        pAttr->type.len)) {
        /* 权限位已强制加密；这里再显式校验一次，双保险 */
        if (!linkDB_State(connHandle, LINK_ENCRYPTED)) {
            return ATT_ERR_INSUFFICIENT_ENCRYPT;
        }
        if (len == 0u || len > BK_EVT_MAX_PAYLOAD) {
            return ATT_ERR_INVALID_VALUE_SIZE;
        }
        BK_GATT_HandleCommand(pValue, len);
        return SUCCESS;
    }

    return ATT_ERR_WRITE_NOT_PERMITTED;
}

static void BK_GATT_HandleCommand(const uint8_t *pValue, uint16_t len)
{
    uint8_t cmd = pValue[0];

    switch (cmd) {
    case BK_CMD_SET_ADV_INTERVAL:
        if (len < 3u) {
            LOG_W(TAG, "Cmd adv interval: bad len");
            return;
        }
        {
            uint16_t ms = BUILD_UINT16(pValue[1], pValue[2]);
            uint16_t interval625;

            if (ms < BK_CMD_MIN_ADV_MS) {
                ms = BK_CMD_MIN_ADV_MS;
            } else if (ms > BK_CMD_MAX_ADV_MS) {
                ms = BK_CMD_MAX_ADV_MS;
            }
            interval625 = (uint16_t)((ms * 8u) / 5u);
            s_advInterval625 = interval625;

            if (s_advCtl && s_advCtl->setBeacon) {
                /* 调间隔不应顺便改变用户此前的路标开关状态 */
                (void)s_advCtl->setBeacon(s_advEnabled, interval625);
            }
            LOG_I(TAG, "Beacon interval set %ums", ms);
        }
        break;

    case BK_CMD_SET_BEACON:
        if (len < 2u) {
            LOG_W(TAG, "Cmd beacon: bad len");
            return;
        }
        if (s_advCtl && s_advCtl->setBeacon) {
            (void)s_advCtl->setBeacon(pValue[1] != 0u, s_advInterval625);
        }
        LOG_I(TAG, "Beacon=%d", pValue[1] != 0u ? 1 : 0);
        break;

    case BK_CMD_CLEAR_COUNTERS:
        s_dropped = 0;
        s_notifyFail = 0;
        LOG_I(TAG, "Counters cleared");
        break;

    case BK_CMD_SET_KEY_EVENTS:
        if (len < 2u) {
            LOG_W(TAG, "Cmd key events: bad len");
            return;
        }
        s_keyEventStreamEnabled = pValue[1] != 0u;
        LOG_I(TAG, "Key events=%d", s_keyEventStreamEnabled ? 1 : 0);
        (void)BK_GATT_EmitDeviceStatus();
        break;

    case BK_CMD_EMIT_STATUS:
        (void)BK_GATT_EmitDeviceStatus();
        break;

    default:
        LOG_W(TAG, "Unknown cmd %02X", cmd);
        break;
    }
}

/* ==================== 连接状态 ==================== */

void BK_GATT_OnConnected(uint16_t connHandle)
{
    /* 单连接：新连接会替换旧句柄；若之前残留了队列则清空 */
    if (s_connHandle != GAP_CONNHANDLE_INIT && s_connHandle != connHandle) {
        s_qTail = s_qHead;
    }
    s_connHandle = connHandle;
    s_connCount = 1;
    s_txBusy = false;
    s_retry = 0;
    s_fragOffset = 0;
    s_pendingSince = 0;
    s_keyEventStreamEnabled = false;
    LOG_I(TAG, "Connected handle=%d", connHandle);
}

void BK_GATT_OnDisconnected(uint16_t connHandle)
{
    if (connHandle == GAP_CONNHANDLE_INIT ||
        connHandle == s_connHandle) {
        s_connHandle = GAP_CONNHANDLE_INIT;
    }
    if (s_connCount > 0u) {
        s_connCount--;
    }
    /* 断链即认为不再有订阅者，未发出的事件不再排队，避免陈旧数据 */
    s_qTail = s_qHead;
    s_txBusy = false;
    s_retry = 0;
    s_pendingSince = 0;
    s_keyEventStreamEnabled = false;
    LOG_I(TAG, "Disconnected handle=%d q=%d", connHandle,
          BK_GATT_GetQueueDepth());
}

void BK_GATT_ReportAdvState(bool enabled, bool beacon)
{
    s_advEnabled = enabled;
    s_advBeacon = beacon;
}

void BK_GATT_ReportLinkDisconnected(uint8_t reason)
{
    s_lastDisconnectReason = reason;
    if (s_linkDownCount < 0xFFu) {
        s_linkDownCount++;
    }
}

void BK_GATT_ReportAdvRestoreFailure(void)
{
    if (s_advRestoreFailures < 0xFFu) {
        s_advRestoreFailures++;
    }
}

void BK_GATT_SetBootResetStatus(uint8_t resetStatus)
{
    s_resetStatus = (uint8_t)(resetStatus & 0x07u);
}

void BK_GATT_SetBootKeepMarker(uint8_t marker)
{
    /* 0x80..0xBF: the last reset followed a link termination. */
    if ((marker & 0xC0u) == 0x80u) {
        s_lastDisconnectReason = (uint8_t)(marker & 0x3Fu);
    }
}

void BK_GATT_ReportHidTxResult(uint8_t status)
{
    if (status == SUCCESS) {
        return;
    }
    if (status == blePending) {
        if (s_hidTxBusy < 0xFFFFu) {
            s_hidTxBusy++;
        }
        return;
    }
    if (status != bleNotReady) {
        if (s_hidTxFail < 0xFFFFu) {
            s_hidTxFail++;
        }
    }
}

void BK_GATT_SetConnectionCount(uint8_t count, uint8_t maxCount)
{
    s_connCount = count;
    s_maxConn = maxCount;
}

void BK_GATT_SetLightSleep(bool active)
{
    s_lightSleep = active;
}

/* ==================== 查询接口 ==================== */

bool BK_GATT_IsSubscribed(void)
{
    uint16_t cfg;

    if (s_connHandle == GAP_CONNHANDLE_INIT) {
        return false;
    }
    if (!linkDB_Up(s_connHandle)) {
        return false;
    }

    cfg = GATTServApp_ReadCharCfg(s_connHandle, s_eventCharCfg);
    return (cfg & GATT_CLIENT_CFG_NOTIFY) ? true : false;
}

bool BK_GATT_IsKeyEventStreamEnabled(void)
{
    return s_keyEventStreamEnabled;
}

bool BK_GATT_HasPending(void)
{
    return s_txBusy || !BK_GATT_QueueEmpty();
}

uint8_t BK_GATT_GetQueueDepth(void)
{
    if (s_qHead >= s_qTail) {
        return (uint8_t)(s_qHead - s_qTail);
    }
    return (uint8_t)(BK_EVT_QUEUE_SIZE - s_qTail + s_qHead);
}

bool BK_GATT_IsTxBusy(void)
{
    return s_txBusy;
}

bool BK_GATT_ShouldBlockSleep(void)
{
    uint32_t now;

    if (!BK_GATT_HasPending()) {
        return false;
    }
    if (s_lightSleep) {
        /* LIGHT 本来就保持连接，重复阻塞没有意义 */
        return false;
    }

    now = BK_GATT_NowMs();
    if (s_pendingSince == 0u) {
        s_pendingSince = now;
        return true;
    }
    return (uint32_t)(now - s_pendingSince) < BK_EVT_SLEEP_BLOCK_MS;
}

/* ==================== 事件入队 ==================== */

int BK_GATT_EmitEvent(uint8_t type, const uint8_t *payload, uint8_t len)
{
    bk_evt_slot_t *slot;

    if (!BK_GATT_IsSubscribed()) {
        /* 无订阅者：直接丢弃并计数，Status 中可观察到 */
        s_dropped++;
        return -1;
    }
    if (len > BK_EVT_MAX_PAYLOAD) {
        LOG_W(TAG, "Payload too long %d", len);
        return -1;
    }
    if (BK_GATT_QueueFull()) {
        s_dropped++;
        LOG_W(TAG, "Queue full, dropped %d", s_dropped);
        return -1;
    }

    slot = &s_queue[s_qHead];
    slot->data[0] = BK_GATT_PROTO_VERSION;
    slot->data[1] = type;
    slot->data[2] = s_seq++;
    slot->data[3] = len;
    if (len > 0u && payload != NULL) {
        memcpy(&slot->data[BK_EVT_HDR_SIZE], payload, len);
    }
    slot->len = (uint8_t)(BK_EVT_HDR_SIZE + len);

    s_qHead = (uint8_t)((s_qHead + 1u) & (BK_EVT_QUEUE_SIZE - 1u));
    if (s_pendingSince == 0u) {
        s_pendingSince = BK_GATT_NowMs();
    }
    BK_GATT_Kick();
    return 0;
}

int BK_GATT_EmitDeviceStatus(void)
{
    bk_status_t status;
    bk_device_status_payload_t payload;

    BK_GATT_BuildStatus(&status);

    payload.flags = status.flags;
    payload.conn_count = status.conn_count;
    payload.max_conn = status.max_conn;
    payload.battery = KBD_Battery_GetLevel();
    payload.charge = (uint8_t)KBD_Battery_GetChargeState();
    payload.layer = KBD_GetCurrentLayer();
    payload.queue_depth = status.queue_depth;
    payload.reserved = 0;
    payload.dropped = status.dropped;
    payload.notify_fail = status.notify_fail;

    return BK_GATT_EmitEvent(BK_EVT_DEVICE_STATUS, (const uint8_t *)&payload,
                             (uint8_t)sizeof(payload));
}

int BK_GATT_EmitLayerChanged(uint8_t oldLayer, uint8_t newLayer)
{
    uint8_t payload[3];

    payload[0] = oldLayer;
    payload[1] = newLayer;
    payload[2] = KBD_GetCurrentLayer();
    return BK_GATT_EmitEvent(BK_EVT_LAYER_CHANGED, payload, sizeof(payload));
}

int BK_GATT_EmitBatteryLow(uint8_t level)
{
    uint8_t payload[2];

    payload[0] = level;
    payload[1] = (uint8_t)KBD_Battery_GetChargeState();
    return BK_GATT_EmitEvent(BK_EVT_BATTERY_LOW, payload, sizeof(payload));
}

int BK_GATT_EmitKeyEvent(uint8_t keyId, uint8_t state,
                         uint8_t actionType, uint8_t modifier,
                         uint8_t param1, uint8_t param2)
{
    bk_key_event_payload_t payload;

    if (!s_keyEventStreamEnabled) {
        return -2;
    }

    payload.key_id = keyId;
    payload.state = state;
    payload.action_type = actionType;
    payload.modifier = modifier;
    payload.param1 = param1;
    payload.param2 = param2;
    payload.layer = KBD_GetCurrentLayer();
    return BK_GATT_EmitEvent(BK_EVT_KEY_EVENT, (const uint8_t *)&payload,
                             (uint8_t)sizeof(payload));
}

/* ==================== 发送 ==================== */

static void BK_GATT_Kick(void)
{
    if (s_taskId == TASK_NO_TASK || s_txBusy) {
        return;
    }
    if (BK_GATT_QueueEmpty()) {
        return;
    }

    {
        uint32_t now = BK_GATT_NowMs();
        uint32_t elapsed = now - s_lastTxClock;

        if (s_lastTxClock != 0u && elapsed < s_rateMs) {
            BK_GATT_ScheduleTx(s_rateMs - elapsed);
            return;
        }
    }

    tmos_set_event(s_taskId, BK_GATT_EVT_TX);
}

static void BK_GATT_ScheduleTx(uint32_t delayMs)
{
    if (s_taskId == TASK_NO_TASK) {
        return;
    }
    if (delayMs == 0u) {
        delayMs = 1u;
    }
    tmos_start_task(s_taskId, BK_GATT_EVT_TX, MS1_TO_SYSTEM_TIME(delayMs));
}

static void BK_GATT_SendNext(void)
{
    uint16_t mtu;

    if (!BK_GATT_IsSubscribed()) {
        /* 订阅者消失：清空队列，不消耗空口 */
        s_qTail = s_qHead;
        s_txBusy = false;
        s_pendingSince = 0;
        return;
    }
    if (BK_GATT_QueueEmpty()) {
        s_txBusy = false;
        s_pendingSince = 0;
        return;
    }

    mtu = ATT_GetMTU(s_connHandle);
    if (mtu < ATT_MTU_SIZE) {
        mtu = ATT_MTU_SIZE;
    }

    BK_GATT_SendOne(mtu);
}

/**
 * @brief 发送一条事件：整包放得下就直发，否则按片依次发送
 *
 * 每次只发一片，下一片在下一轮 TMOS 事件里继续，避免在回调中长循环。
 */
static void BK_GATT_SendOne(uint16_t mtu)
{
    bk_evt_slot_t *slot;
    attHandleValueNoti_t noti;
    bStatus_t status;
    uint16_t maxPayload;
    uint16_t total;
    uint16_t chunkMax = 0;
    uint16_t chunk = 0;
    uint16_t fragLen = 0;
    uint8_t fragPacket[BK_EVT_MAX_PACKET];
    uint8_t fragTotal = 1u;

    slot = &s_queue[s_qTail];

    /* 新事件开始时装载原始包 */
    if (s_fragOffset == 0u) {
        s_curLen = slot->len;
        memcpy(s_curPacket, slot->data, slot->len);
    }

    total = s_curLen;
    maxPayload = (uint16_t)(mtu - 3u);

    if (maxPayload > BK_EVT_MAX_PACKET) {
        maxPayload = BK_EVT_MAX_PACKET;
    }

    if (total <= maxPayload) {
        noti.pValue = GATT_bm_alloc(s_connHandle, ATT_HANDLE_VALUE_NOTI,
                                    total, NULL, 0);
        if (noti.pValue == NULL) {
            status = bleMemAllocError;
        } else {
            memcpy(noti.pValue, s_curPacket, total);
            noti.len = total;
            noti.handle = s_attrTbl[BK_ATTR_EVENT_IDX].handle;
            status = GATT_Notification(s_connHandle, &noti, FALSE);
            if (status != SUCCESS) {
                GATT_bm_free((gattMsg_t *)&noti, ATT_HANDLE_VALUE_NOTI);
            }
        }
    } else {
        /* 分片：剩余容量 = maxPayload - 分片头 */
        if (maxPayload <= BK_FRAG_HDR_SIZE) {
            /* MTU 太小，无法承载分片；按未发送丢弃并计数 */
            LOG_W(TAG, "MTU %d too small to fragment", mtu);
            status = bleInvalidRange;
        } else {
            chunkMax = (uint16_t)(maxPayload - BK_FRAG_HDR_SIZE);
            chunk = (uint16_t)((total - s_fragOffset) > chunkMax
                                   ? chunkMax
                                   : (total - s_fragOffset));
            fragTotal = (uint8_t)((total + chunkMax - 1u) / chunkMax);
            fragLen = (uint16_t)(BK_FRAG_HDR_SIZE + chunk);

            fragPacket[0] = BK_GATT_PROTO_VERSION;
            fragPacket[1] = BK_EVT_FRAGMENT;
            fragPacket[2] = s_curPacket[2]; /* 沿用原始 seq */
            fragPacket[3] = (uint8_t)(BK_FRAG_PAYLOAD_HDR + chunk);
            fragPacket[4] = s_curPacket[1]; /* 原始事件类型 */
            fragPacket[5] = (uint8_t)(total & 0xFFu);
            fragPacket[6] = (uint8_t)((total >> 8) & 0xFFu);
            fragPacket[7] = (uint8_t)(s_fragOffset / chunkMax);
            fragPacket[8] = fragTotal;
            memcpy(&fragPacket[BK_FRAG_HDR_SIZE], &s_curPacket[s_fragOffset],
                   chunk);

            noti.pValue = GATT_bm_alloc(s_connHandle, ATT_HANDLE_VALUE_NOTI,
                                        fragLen, NULL, 0);
            if (noti.pValue == NULL) {
                status = bleMemAllocError;
            } else {
                memcpy(noti.pValue, fragPacket, fragLen);
                noti.len = fragLen;
                noti.handle = s_attrTbl[BK_ATTR_EVENT_IDX].handle;
                status = GATT_Notification(s_connHandle, &noti, FALSE);
                if (status != SUCCESS) {
                    GATT_bm_free((gattMsg_t *)&noti, ATT_HANDLE_VALUE_NOTI);
                }
            }
        }
    }

    if (status == SUCCESS) {
        s_retry = 0;
        s_lastTxClock = BK_GATT_NowMs();

        if (total > maxPayload) {
            /* 还有后续分片：记录进度，等下一轮继续 */
            s_fragOffset = (uint16_t)(s_fragOffset + chunk);
            if (s_fragOffset < total) {
                BK_GATT_ScheduleTx(s_rateMs);
                return;
            }
        }

        s_fragOffset = 0;
        s_qTail = (uint8_t)((s_qTail + 1u) & (BK_EVT_QUEUE_SIZE - 1u));
        s_txBusy = false;
        if (BK_GATT_QueueEmpty()) {
            s_pendingSince = 0;
        }
        BK_GATT_Kick();
        return;
    }

    /* 失败：保留进度，按次数重试；超过上限才丢弃并计数 */
    if ((status == blePending || status == bleMemAllocError) &&
        s_retry < BK_EVT_MAX_RETRY) {
        s_retry++;
        LOG_D(TAG, "Notify busy %02X, retry %d", status, s_retry);
        s_txBusy = true;
        if (s_taskId != TASK_NO_TASK) {
            tmos_start_task(s_taskId, BK_GATT_EVT_RETRY,
                            MS1_TO_SYSTEM_TIME(BK_EVT_RETRY_MS));
        }
        return;
    }

    s_notifyFail++;
    s_dropped++;
    s_fragOffset = 0;
    s_qTail = (uint8_t)((s_qTail + 1u) & (BK_EVT_QUEUE_SIZE - 1u));
    s_txBusy = false;
    s_retry = 0;
    LOG_W(TAG, "Notify failed %02X, fail=%d dropped=%d", status,
          s_notifyFail, s_dropped);
    if (BK_GATT_QueueEmpty()) {
        s_pendingSince = 0;
    }
    BK_GATT_Kick();
}

/* ==================== TMOS ==================== */

uint16_t BK_GATT_ProcessEvent(uint8_t taskId, uint16_t events)
{
    (void)taskId;

    if (events & SYS_EVENT_MSG) {
        uint8_t *pMsg = tmos_msg_receive(s_taskId);
        if (pMsg != NULL) {
            tmos_msg_deallocate(pMsg);
        }
        return (uint16_t)(events ^ SYS_EVENT_MSG);
    }

    if (events & BK_GATT_EVT_TX) {
        s_txBusy = true;
        BK_GATT_SendNext();
        return (uint16_t)(events ^ BK_GATT_EVT_TX);
    }

    if (events & BK_GATT_EVT_RETRY) {
        if (s_txBusy) {
            BK_GATT_SendNext();
        } else {
            BK_GATT_Kick();
        }
        return (uint16_t)(events ^ BK_GATT_EVT_RETRY);
    }

    return 0;
}

/******************************** endfile @ bk_gatt_service *****************/
