/********************************** (C) COPYRIGHT *******************************
 * File Name          : ble_hid.c
 * Author             : Custom Keyboard Library
 * Version            : V1.0
 * Date               : 2024/11/07
 * Description        : 蓝牙 HID 层封装实现
 *******************************************************************************/

#include "ble_hid.h"
#include "ble_hid_service.h"
#include "kbd_mode_config.h"
#include "battservice.h"
#include "devinfoservice.h"
#include "scanparamservice.h"
#include "bk_gatt_service.h"
#include "debug.h"
#include "kbd_battery.h"
#include <string.h>

#define TAG "BLE"

/* ==================== 常量定义 ==================== */

// 参数更新延迟（625us 单位）
#define PARAM_UPDATE_DELAY 12800

// 安全请求延迟（对齐 WCH 官方 HID 例程）
#define SECURITY_REQ_DELAY 4800

// PHY 更新延迟
#define PHY_UPDATE_DELAY 1600
#define BLE_SCAN_RSP_MAX_LEN 31
#define BLE_ADV_MAX_LEN 31
#define BLE_ADV_RESTORE_DELAY_MS 100u
#define BLE_ADV_RESTORE_RETRY_MS 500u
#define BLE_ADV_RECOVERY_DELAY_MS 1500u
#define BLE_ADV_DISABLE_SETTLE_MS 80u
#define BLE_ADV_RESTORE_MAX_ATTEMPTS 6u
#define BLE_BEACON_RESUME_DELAY_MS 10000u
#define BLE_SECURITY_RETRY_MS 1000u
#define BLE_SECURITY_MAX_ATTEMPTS 2u
#ifndef BLE_CONNECTED_BEACON_DEFAULT
#define BLE_CONNECTED_BEACON_DEFAULT false
#endif
/* Flags(3) + Appearance(4) 之外，adv 里还能放的最大名称长度 */
#define BLE_ADV_NAME_MAX (BLE_ADV_MAX_LEN - 3 - 4 - 2)

/* ==================== 全局变量 ==================== */

uint8_t bleHidTaskId = INVALID_TASK_ID;

/* ==================== 私有变量 ==================== */

static gapRole_States_t g_ble_state = GAPROLE_INIT;
static uint16_t g_conn_handle = GAP_CONNHANDLE_INIT;
static ble_hid_callbacks_t *g_pCallbacks = NULL;
static uint8_t g_keyboard_leds = 0;
static bool g_auto_resume_advertising = true;
/*
 * Windows works reliably only when the BLE controller is not asked to run a
 * second advertising state during bonding/HID traffic. Keep the 128-bit GATT
 * service available on the existing Windows link, but stop connected-state
 * beacon advertising by default. It remains runtime-selectable via Command.
 */
static bool g_beacon_enabled = BLE_CONNECTED_BEACON_DEFAULT;
static bool g_beacon_active = false;
static uint16_t g_beacon_interval = BK_ADV_BEACON_INT_DEFAULT;
/* 断链恢复必须离开 GAP 回调上下文，等 linkDB 清理完成后重新开广播。 */
static gapRole_States_t g_pending_app_state = GAPROLE_INIT;
static uint8_t g_adv_restart_stage = 0;
static uint8_t g_adv_restore_attempts = 0;
static uint8_t g_security_req_attempts = 0;
static uint16_t g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
// HID 配置
static hidDevCfg_t g_hidDevCfg = {
    BLE_HID_IDLE_TIMEOUT,  // 空闲超时
    HID_KBD_FLAGS          // HID 特性标志
};

/*
 * 广播数据：Flags + Appearance + 完整/缩短名称。
 *
 * 名称必须放在 advertising 数据里，因为连接态路标广播是不可连接广播
 * （GAP_ADTYPE_ADV_NONCONN_IND），链路层不会发送扫描响应。
 */
static uint8_t g_advertData[BLE_ADV_MAX_LEN];
static uint8_t g_advertDataLen = 0;

// 扫描响应数据（运行时按设备名拼接）
static uint8_t g_scanRspData[BLE_SCAN_RSP_MAX_LEN];
static uint8_t g_scanRspDataLen = 0;

// 设备名称（GATT Device Name，固定 21 字节，超长截断）
static uint8_t g_attDeviceName[GAP_DEVICE_NAME_LEN];

/* ==================== 私有函数声明 ==================== */

static void BLE_HID_ProcessTMOSMsg (tmos_event_hdr_t *pMsg);
static uint8_t BLE_HID_RptCallback (uint8_t id, uint8_t type, uint16_t uuid,
                                    uint8_t oper, uint16_t *pLen, uint8_t *pData);
static void BLE_HID_EvtCallback (uint8_t evt);
static void BLE_HID_StateCallback (gapRole_States_t newState, gapRoleEvent_t *pEvent);
static void BLE_HID_BuildDeviceNameData (void);
static uint8_t BLE_HID_ReadBatteryLevel (void);
static void BLE_HID_ApplyAdvertisingParams (void);
static void BLE_HID_ApplyBeaconParams (void);
static bStatus_t BLE_HID_EnableNormalAdvertising (void);
static int BLE_HID_SetBeacon (bool enable, uint16_t interval625);
static void BLE_HID_ScheduleAdvRestore (uint32_t delayMs);
static void BLE_HID_HandleAdvRestore (void);
static void BLE_HID_HandleAdvRecovery (void);
static void BLE_HID_HandleBeaconResume (void);
static void BLE_HID_QueueAppState (gapRole_States_t state);
static int BLE_HID_RecordHidTxResult (int status);

static const bk_adv_control_t g_advControl = {
    BLE_HID_SetBeacon
};

// HID 设备回调
static hidDevCB_t g_hidDevCallbacks = {
    BLE_HID_RptCallback,   // 报告回调
    BLE_HID_EvtCallback,   // 事件回调
    NULL,                  // Passcode 回调
    BLE_HID_StateCallback  // 状态回调
};

static void BLE_HID_BuildDeviceNameData (void) {
    const char *name = BLE_DEVICE_NAME;
    uint8_t nameLen = (uint8_t)strlen (name);
    uint8_t advNameLen = nameLen;
    uint8_t advNameType = GAP_ADTYPE_LOCAL_NAME_COMPLETE;
    uint8_t cursor = 0;

    if (nameLen > GAP_DEVICE_NAME_LEN) {
        nameLen = GAP_DEVICE_NAME_LEN;
    }

    memset (g_attDeviceName, 0, sizeof (g_attDeviceName));
    memcpy (g_attDeviceName, name, nameLen);

    /* ===== advertising 数据：Flags + Appearance + 名称 ===== */
    memset (g_advertData, 0, sizeof (g_advertData));
    cursor = 0;

    g_advertData[cursor++] = 0x02;
    g_advertData[cursor++] = GAP_ADTYPE_FLAGS;
    g_advertData[cursor++] =
        GAP_ADTYPE_FLAGS_GENERAL | GAP_ADTYPE_FLAGS_BREDR_NOT_SUPPORTED;

    g_advertData[cursor++] = 0x03;
    g_advertData[cursor++] = GAP_ADTYPE_APPEARANCE;
    g_advertData[cursor++] = LO_UINT16 (GAP_APPEARE_HID_KEYBOARD);
    g_advertData[cursor++] = HI_UINT16 (GAP_APPEARE_HID_KEYBOARD);

    if (advNameLen > BLE_ADV_NAME_MAX) {
        advNameLen = BLE_ADV_NAME_MAX;
        advNameType = GAP_ADTYPE_LOCAL_NAME_SHORT;
    }
    if (advNameLen > 0 && (cursor + advNameLen + 2) <= BLE_ADV_MAX_LEN) {
        g_advertData[cursor++] = (uint8_t)(advNameLen + 1);
        g_advertData[cursor++] = advNameType;
        memcpy (&g_advertData[cursor], name, advNameLen);
        cursor += advNameLen;
    }
    g_advertDataLen = cursor;

    /*
     * ===== 扫描响应：16-bit UUID + 自定义 UUID + 连接参数 =====
     *
     * 名称已放进 advertising 数据，这里不再重复，把有限空间让给
     * 服务 UUID 与连接参数；不可连接路标广播不会发送扫描响应，
     * 因此名称必须留在 advertising 数据里。
     */
    memset (g_scanRspData, 0, sizeof (g_scanRspData));
    cursor = 0;

    // 服务 UUID（便于扫描端快速识别 HID 设备）
    if ((BLE_SCAN_RSP_MAX_LEN - cursor) >= 6) {
        g_scanRspData[cursor++] = 0x05;
        g_scanRspData[cursor++] = GAP_ADTYPE_16BIT_MORE;
        g_scanRspData[cursor++] = LO_UINT16 (HID_SERV_UUID);
        g_scanRspData[cursor++] = HI_UINT16 (HID_SERV_UUID);
        g_scanRspData[cursor++] = LO_UINT16 (BATT_SERV_UUID);
        g_scanRspData[cursor++] = HI_UINT16 (BATT_SERV_UUID);
    }

    /*
     * 厂商自定义 128-bit 服务 UUID：便于浏览器按服务筛选。
     *
     * 注意：连接态路标广播是不可连接广播，链路层不会发送扫描响应，
     * 此时浏览器只能按名称筛选；文档中已注明该限制。
     */
    {
        static const uint8_t customSvcUuid[ATT_UUID_SIZE] =
            BK_GATT_UUID_SERVICE_INIT;

        if ((uint16_t)(BLE_SCAN_RSP_MAX_LEN - cursor) >=
            (2u + (uint8_t)ATT_UUID_SIZE)) {
            g_scanRspData[cursor++] = 1u + ATT_UUID_SIZE;
            g_scanRspData[cursor++] = 0x07; /* Complete list of 128-bit UUIDs */
            memcpy (&g_scanRspData[cursor], customSvcUuid, ATT_UUID_SIZE);
            cursor += ATT_UUID_SIZE;
        }
    }

    /*
     * 连接参数范围仅在扫描响应还有空间时才附上；它只是给扫描端的
     * 提示，优先级低于服务 UUID。
     */
    if ((BLE_SCAN_RSP_MAX_LEN - cursor) >= 6) {
        g_scanRspData[cursor++] = 0x05;
        g_scanRspData[cursor++] = GAP_ADTYPE_SLAVE_CONN_INTERVAL_RANGE;
        g_scanRspData[cursor++] = LO_UINT16 (BLE_CONN_INT_MIN);
        g_scanRspData[cursor++] = HI_UINT16 (BLE_CONN_INT_MIN);
        g_scanRspData[cursor++] = LO_UINT16 (BLE_CONN_INT_MAX);
        g_scanRspData[cursor++] = HI_UINT16 (BLE_CONN_INT_MAX);
    }

    g_scanRspDataLen = cursor;
}

static uint8_t BLE_HID_ReadBatteryLevel (void) {
    return KBD_Battery_GetLevel();
}

static void BLE_HID_ApplyAdvertisingParams (void) {
    GAP_SetParamValue (TGAP_DISC_ADV_INT_MIN, BLE_ADV_INT_MIN);
    GAP_SetParamValue (TGAP_DISC_ADV_INT_MAX, BLE_ADV_INT_MAX);
    GAP_SetParamValue (TGAP_LIM_ADV_TIMEOUT, BLE_ADV_TIMEOUT);
}

/**
 * @brief 按未连接策略恢复普通广播
 *
 * 同时更新 GATT Status 中的广播标记，避免 SetParameter 失败后仍显示
 * “正在广播”。
 */
static bStatus_t BLE_HID_EnableNormalAdvertising (void) {
    uint8_t enable = TRUE;
    bStatus_t status;

    BLE_HID_ApplyAdvertisingParams ();
    status = GAPRole_SetParameter (GAPROLE_ADVERT_ENABLED,
                                   sizeof (uint8_t), &enable);
    if (status != SUCCESS) {
        LOG_W (TAG, "Advertising restore failed: %02X", status);
        BK_GATT_ReportAdvState (false, false);
        return status;
    }

    BK_GATT_ReportAdvState (true, false);
    return SUCCESS;
}

static void BLE_HID_ScheduleAdvRestore (uint32_t delayMs) {
    if (!g_auto_resume_advertising || BLE_HID_IsConnected ()) {
        return;
    }

    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT);
    tmos_start_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT,
                     MS1_TO_SYSTEM_TIME (delayMs));
}

static void BLE_HID_HandleAdvRestore (void) {
    bStatus_t status;

    if (BLE_HID_IsConnected ()) {
        return;
    }
    if (!g_auto_resume_advertising) {
        BK_GATT_ReportAdvState (false, false);
        return;
    }

    /*
     * Always stop the old advertiser first. A stale CONNECTED_ADV slot can
     * otherwise retain ADV_NONCONN_IND even after the link is gone, leaving
     * the blue LED blinking while Windows can no longer create a new link.
     */
    if (g_adv_restart_stage == 0u) {
        uint8_t disable = FALSE;
        (void)GAPRole_SetParameter (GAPROLE_ADVERT_ENABLED,
                                    sizeof (disable), &disable);
        g_adv_restart_stage = 1u;
        tmos_start_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT,
                         MS1_TO_SYSTEM_TIME (BLE_ADV_DISABLE_SETTLE_MS));
        return;
    }

    g_adv_restart_stage = 0u;
    /*
     * Must run outside GAPRole's state callback. On the callback path,
     * linkDB may still count the terminating link and the stack consequently
     * turns ADV_IND into non-connectable ADV_NONCONN_IND.
     */
    status = BLE_HID_EnableNormalAdvertising ();
    if (status != SUCCESS) {
        BK_GATT_ReportAdvRestoreFailure ();
        g_adv_restore_attempts++;
        if (g_adv_restore_attempts >= BLE_ADV_RESTORE_MAX_ATTEMPTS) {
            LOG_E (TAG, "Advertising restore exhausted, reset MCU");
            SYS_ResetExecute ();
            return;
        }
        tmos_start_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT,
                         MS1_TO_SYSTEM_TIME (BLE_ADV_RESTORE_RETRY_MS));
        return;
    }

    g_adv_restore_attempts = 0;
    /* Confirm that the controller really entered advertising state. */
    tmos_start_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT,
                     MS1_TO_SYSTEM_TIME (BLE_ADV_RECOVERY_DELAY_MS));
}

static void BLE_HID_HandleAdvRecovery (void) {
    uint8_t state = (g_ble_state & GAPROLE_STATE_ADV_MASK);

    if (BLE_HID_IsConnected ()) {
        return;
    }
    if (!g_auto_resume_advertising) {
        BK_GATT_ReportAdvState (false, false);
        return;
    }
    if (state == GAPROLE_ADVERTISING) {
        g_adv_restore_attempts = 0;
        BK_GATT_ReportAdvState (true, false);
        return;
    }

    /* The enable request was accepted but no advertising state arrived. */
    g_adv_restore_attempts++;
    if (g_adv_restore_attempts >= BLE_ADV_RESTORE_MAX_ATTEMPTS) {
        LOG_E (TAG, "Advertising state recovery exhausted, reset MCU");
        SYS_ResetExecute ();
        return;
    }
    g_adv_restart_stage = 0u;
    BLE_HID_ScheduleAdvRestore (BLE_ADV_RESTORE_DELAY_MS);
}

static void BLE_HID_HandleBeaconResume (void) {
    uint8_t advert = TRUE;
    bStatus_t status;

    if (!g_beacon_enabled || !BLE_HID_IsConnected () ||
        g_beacon_resume_handle == GAP_CONNHANDLE_INIT ||
        g_beacon_resume_handle != g_conn_handle) {
        return;
    }

    /*
     * Delay CONNECTED_ADV until Windows has completed encryption and HID
     * enumeration. Enabling NONCONN_IND immediately after connect can make
     * the WCH stack miss the security-manager exchange.
     */
    BLE_HID_ApplyBeaconParams ();
    status = GAPRole_SetParameter (GAPROLE_ADVERT_ENABLED,
                                   sizeof (advert), &advert);
    if (status != SUCCESS) {
        LOG_W (TAG, "Delayed beacon resume failed: %02X", status);
        g_beacon_active = false;
        BK_GATT_ReportAdvState (false, false);
        return;
    }

    g_beacon_active = true;
    LOG_I (TAG, "Beacon advertising resumed after connect delay");
    BK_GATT_ReportAdvState (true, true);
}

static void BLE_HID_QueueAppState (gapRole_States_t state) {
    /*
     * RGB, storage and logging must not execute inside the BLE stack's GAP
     * callback. Keep only the newest state and let the BLE task deliver it.
     */
    g_pending_app_state = state;
    tmos_set_event (bleHidTaskId, BLE_HID_APP_STATE_EVT);
}

static int BLE_HID_RecordHidTxResult (int status) {
    BK_GATT_ReportHidTxResult ((uint8_t)status);
    return status;
}

/**
 * @brief 断链后的统一清理
 *
 * 协议栈在两种路径下都会断开链路：
 *   - CONNECTED      -> WAITING
 *   - CONNECTED_ADV  -> ADVERTISING（反汇编确认，不会经过 WAITING）
 * 所以清理必须由 GAP_LINK_TERMINATED_EVENT 触发，而不是绑定某个状态。
 */
static void BLE_HID_HandleLinkTerminated (uint8_t reason) {
    uint16_t connHandle = g_conn_handle;

    tmos_stop_task (bleHidTaskId, BLE_HID_SECURITY_REQ_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_PARAM_UPDATE_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
    BK_GATT_OnDisconnected (connHandle);
    BK_GATT_ReportLinkDisconnected (reason);
    BK_GATT_SetConnectionCount (0, PERIPHERAL_MAX_CONNECTION);
    g_conn_handle = GAP_CONNHANDLE_INIT;
    g_beacon_active = false;
    g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
    g_adv_restart_stage = 0u;
    g_adv_restore_attempts = 0u;
    g_security_req_attempts = 0u;
    BK_GATT_ReportAdvState (false, false);
    /* Survive an unexpected reset long enough for the next Status read. */
    SYS_ResetKeepBuf ((uint8_t)(0x80u | (reason & 0x3Fu)));
    LOG_I (TAG, "Disconnected, handle=%d reason=%02X", connHandle, reason);
}

/*
 * 连接态路标广播参数：
 * - 低占空比（默认 1s）
 * - 不限时（TGAP_LIM_ADV_TIMEOUT = 0）
 * - 广播类型保持 ADV_IND；协议栈在达到从机连接上限时会自动改成
 *   GAP_ADTYPE_ADV_NONCONN_IND，因此无需我们自己判断。
 */
static void BLE_HID_ApplyBeaconParams (void) {
    GAP_SetParamValue (TGAP_DISC_ADV_INT_MIN, g_beacon_interval);
    GAP_SetParamValue (TGAP_DISC_ADV_INT_MAX, g_beacon_interval);
    GAP_SetParamValue (TGAP_LIM_ADV_TIMEOUT, 0);
}

static int BLE_HID_SetBeacon (bool enable, uint16_t interval625) {
    uint8_t advert = FALSE;

    if (interval625 < BK_ADV_BEACON_INT_MIN) {
        interval625 = BK_ADV_BEACON_INT_MIN;
    } else if (interval625 > BK_ADV_BEACON_INT_MAX) {
        interval625 = BK_ADV_BEACON_INT_MAX;
    }

    g_beacon_enabled = enable;
    g_beacon_interval = interval625;

    if (!BLE_HID_IsConnected ()) {
        BK_GATT_ReportAdvState (true, false);
        return 0;
    }

    /*
     * 库在链路建立时会自行清掉 gapRole_AdvEnabled，
     * 所以这里要显式重新使能或关闭。
     */
    if (enable) {
        BLE_HID_ApplyBeaconParams ();
        advert = TRUE;
    } else {
        advert = FALSE;
    }

    {
        bStatus_t status = GAPRole_SetParameter (
            GAPROLE_ADVERT_ENABLED, sizeof (uint8_t), &advert);
        if (status != SUCCESS) {
            LOG_W (TAG, "Beacon set %d failed: %02X", enable ? 1 : 0, status);
            return -1;
        }
    }

    g_beacon_active = enable ? true : false;
    LOG_I (TAG, "Beacon %s, int=%d", enable ? "on" : "off", g_beacon_interval);
    BK_GATT_ReportAdvState (g_beacon_active, g_beacon_active);
    return 0;
}

int BLE_HID_SetBeaconAdvertising (bool enable, uint16_t interval625) {
    return BLE_HID_SetBeacon (enable, interval625);
}

/* ==================== 初始化实现 ==================== */

int BLE_HID_Init (ble_hid_callbacks_t *pCBs) {
    g_pCallbacks = pCBs;
    g_auto_resume_advertising = true;
    BLE_HID_BuildDeviceNameData();

    // 注册 TMOS 任务
    bleHidTaskId = TMOS_ProcessEventRegister (BLE_HID_ProcessEvent);

    // 设置 GAP 角色参数
    {
        uint8_t enable = TRUE;  // BLE 模式自动开始广播（WCH Application 示例方式）
        BLE_HID_ApplyAdvertisingParams();
        GAPRole_SetParameter (GAPROLE_ADVERT_ENABLED, sizeof (uint8_t), &enable);
        GAPRole_SetParameter (GAPROLE_ADVERT_DATA, g_advertDataLen, g_advertData);
        GAPRole_SetParameter (GAPROLE_SCAN_RSP_DATA, g_scanRspDataLen, g_scanRspData);
    }

    // 设置 GAP 特性
    GGS_SetParameter (GGS_DEVICE_NAME_ATT, GAP_DEVICE_NAME_LEN, (void *)g_attDeviceName);

    // 设置初始连接参数，后续再请求同一组值。初始 3 秒超时过短，
    // 一次协议栈瞬时停顿就会被主机判为监督超时。
    {
        gapPeriConnectParams_t connParams;
        connParams.intervalMin = BLE_CONN_INT_MIN;
        connParams.intervalMax = BLE_CONN_INT_MAX;
        connParams.latency = BLE_SLAVE_LATENCY;
        connParams.timeout = BLE_CONN_TIMEOUT;
        GGS_SetParameter (GGS_PERI_CONN_PARAM_ATT, sizeof (gapPeriConnectParams_t), &connParams);
    }

    // 设置 Bond Manager 参数
    {
        uint32_t passcode = 0;
        uint8_t pairMode = BLE_PAIRING_MODE;
        uint8_t mitm = BLE_MITM_MODE;
        uint8_t ioCap = BLE_IO_CAPABILITIES;
        uint8_t bonding = BLE_BONDING_MODE;
        uint8_t bondFailAction = GAPBOND_FAIL_INITIATE_PAIRING;

        GAPBondMgr_SetParameter (GAPBOND_PERI_DEFAULT_PASSCODE, sizeof (uint32_t), &passcode);
        GAPBondMgr_SetParameter (GAPBOND_PERI_PAIRING_MODE, sizeof (uint8_t), &pairMode);
        GAPBondMgr_SetParameter (GAPBOND_PERI_MITM_PROTECTION, sizeof (uint8_t), &mitm);
        GAPBondMgr_SetParameter (GAPBOND_PERI_IO_CAPABILITIES, sizeof (uint8_t), &ioCap);
        GAPBondMgr_SetParameter (GAPBOND_PERI_BONDING_ENABLED, sizeof (uint8_t), &bonding);
        GAPBondMgr_SetParameter (GAPBOND_BOND_FAIL_ACTION, sizeof (uint8_t), &bondFailAction);
    }

    // 设置电池参数
    {
        uint8_t critical = 6;
        Batt_SetParameter (BATT_PARAM_CRITICAL_LEVEL, sizeof (uint8_t), &critical);
        Batt_RegisterMeasureCB (BLE_HID_ReadBatteryLevel);
    }

    // 注册 HID 设备回调
    HidDev_Register (&g_hidDevCfg, &g_hidDevCallbacks);

    // 初始化 HID 设备：依次添加 GAP/GATT/DevInfo/Battery/ScanParam 服务
    // 必须在 HidKbdMouse_AddService() 之前调用，因为后者需要 Batt_AddService() 已完成
    HidDev_Init();

    // 添加 HID 服务（必须在 HidDev_Init 之后，因为需要电池服务句柄）
    HidKbdMouse_AddService();

    // 注册厂商自定义 GATT 事件服务（在开始广播之前完成，避免服务发现不完整）
    BK_GATT_Init (&g_advControl);
    BK_GATT_SetConnectionCount (0, PERIPHERAL_MAX_CONNECTION);

    LOG_I (TAG, "Init done");

    return 0;
}

/* ==================== TMOS 事件处理 ==================== */

uint16_t BLE_HID_ProcessEvent (uint8_t task_id, uint16_t events) {
    if (events & SYS_EVENT_MSG) {
        uint8_t *pMsg = tmos_msg_receive (bleHidTaskId);
        if (pMsg) {
            BLE_HID_ProcessTMOSMsg ((tmos_event_hdr_t *)pMsg);
            tmos_msg_deallocate (pMsg);
        }
        return (events ^ SYS_EVENT_MSG);
    }

    if (events & BLE_HID_PARAM_UPDATE_EVT) {
        // 请求连接参数更新（latency=0 对齐官方示例，避免主机拒绝更新请求）
        GAPRole_PeripheralConnParamUpdateReq (g_conn_handle,
                                              BLE_CONN_INT_MIN,
                                              BLE_CONN_INT_MAX,
                                              0,
                                              BLE_CONN_TIMEOUT,
                                              bleHidTaskId);
        return (events ^ BLE_HID_PARAM_UPDATE_EVT);
    }

    if (events & BLE_HID_SECURITY_REQ_EVT) {
        uint8_t state = (g_ble_state & GAPROLE_STATE_ADV_MASK);

        if ((state == GAPROLE_CONNECTED || state == GAPROLE_CONNECTED_ADV) &&
            g_conn_handle != GAP_CONNHANDLE_INIT) {
            if (linkDB_State (g_conn_handle, LINK_ENCRYPTED)) {
                g_security_req_attempts = 0;
                LOG_I (TAG, "Security already active");
            } else if (g_security_req_attempts >= BLE_SECURITY_MAX_ATTEMPTS) {
                LOG_W (TAG, "Security not established, restart link");
                GAPRole_TerminateLink (g_conn_handle);
            } else {
                bStatus_t status;

                g_security_req_attempts++;
                status = GAPBondMgr_PeriSecurityReq (g_conn_handle);
                if (status != SUCCESS) {
                    LOG_W (TAG, "Security req failed: %02X attempt=%d",
                           status, g_security_req_attempts);
                    if (g_security_req_attempts < BLE_SECURITY_MAX_ATTEMPTS) {
                        tmos_start_task (bleHidTaskId, BLE_HID_SECURITY_REQ_EVT,
                                         MS1_TO_SYSTEM_TIME (BLE_SECURITY_RETRY_MS));
                    } else {
                        GAPRole_TerminateLink (g_conn_handle);
                    }
                } else {
                    LOG_I (TAG, "Security req attempt=%d", g_security_req_attempts);
                }
            }
        }

        return (events ^ BLE_HID_SECURITY_REQ_EVT);
    }

    if (events & BLE_HID_PHY_UPDATE_EVT) {
        // 请求 PHY 更新到 2M
        GAPRole_UpdatePHY (g_conn_handle, 0,
                           GAP_PHY_BIT_LE_2M, GAP_PHY_BIT_LE_2M, 0);
        return (events ^ BLE_HID_PHY_UPDATE_EVT);
    }

    if (events & BLE_HID_ADV_RESTORE_EVT) {
        BLE_HID_HandleAdvRestore ();
        return (events ^ BLE_HID_ADV_RESTORE_EVT);
    }

    if (events & BLE_HID_ADV_RECOVERY_EVT) {
        BLE_HID_HandleAdvRecovery ();
        return (events ^ BLE_HID_ADV_RECOVERY_EVT);
    }

    if (events & BLE_HID_BEACON_RESUME_EVT) {
        BLE_HID_HandleBeaconResume ();
        return (events ^ BLE_HID_BEACON_RESUME_EVT);
    }

    if (events & BLE_HID_APP_STATE_EVT) {
        gapRole_States_t state = g_pending_app_state;
        if (g_pCallbacks && g_pCallbacks->onStateChange) {
            g_pCallbacks->onStateChange (state);
        }
        return (events ^ BLE_HID_APP_STATE_EVT);
    }

    return 0;
}

static void BLE_HID_ProcessTMOSMsg (tmos_event_hdr_t *pMsg) {
    switch (pMsg->event) {
    default:
        break;
    }
}

/* ==================== 连接管理实现 ==================== */

int BLE_HID_StartAdvertising (void) {
    g_auto_resume_advertising = true;
    g_beacon_active = false;
    g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
    g_adv_restart_stage = 0u;
    g_adv_restore_attempts = 0u;
    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
    if (BLE_HID_EnableNormalAdvertising() != SUCCESS) {
        return -1;
    }

    LOG_I (TAG, "Start advertising");
    return 0;
}

int BLE_HID_StopAdvertising (void) {
    uint8_t enable = FALSE;
    GAPRole_SetParameter (GAPROLE_ADVERT_ENABLED, sizeof (uint8_t), &enable);

    LOG_I (TAG, "Stop advertising");
    g_beacon_active = false;
    g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
    g_adv_restart_stage = 0u;
    g_adv_restore_attempts = 0u;
    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT);
    tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
    BK_GATT_ReportAdvState (false, false);
    return 0;
}

void BLE_HID_SetAutoResumeAdvertising (bool enable) {
    g_auto_resume_advertising = enable;
    if (!enable) {
        tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT);
        tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT);
        tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
        g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
    }
    LOG_I (TAG, "Auto advertising=%d", enable ? 1 : 0);
}

int BLE_HID_Disconnect (void) {
    if (g_conn_handle != GAP_CONNHANDLE_INIT) {
        GAPRole_TerminateLink (g_conn_handle);
        LOG_I (TAG, "Disconnect");
    }
    return 0;
}

bool BLE_HID_IsConnected (void) {
    uint8_t state = (g_ble_state & GAPROLE_STATE_ADV_MASK);
    return (state == GAPROLE_CONNECTED || state == GAPROLE_CONNECTED_ADV);
}

bool BLE_HID_IsKeyboardReady (void) {
    return HidDev_IsReportReady (HID_RPT_ID_KEY_IN,
                                 HID_REPORT_TYPE_INPUT) ? true : false;
}

gapRole_States_t BLE_HID_GetState (void) {
    return g_ble_state;
}

int BLE_HID_ClearBonds (void) {
    bStatus_t status = HidDev_SetParameter (HIDDEV_ERASE_ALLBONDS, 0, NULL);
    if (status != SUCCESS) {
        LOG_W (TAG, "Clear bonds failed: %02X", status);
        return -1;
    }
    LOG_I (TAG, "Clear bonds");
    return 0;
}

uint8_t BLE_HID_GetBondCount (void) {
    uint8_t count = 0;
    GAPBondMgr_GetParameter (GAPBOND_BOND_COUNT, &count);
    return count;
}

/* ==================== HID 报告发送实现 ==================== */

int BLE_HID_SendKeyboardReport (uint8_t modifier, uint8_t *keys, uint8_t key_count) {
    if (!BLE_HID_IsConnected()) {
        return -1;
    }

    uint8_t buf[8] = {0};
    buf[0] = modifier;
    buf[1] = 0;  // Reserved

    uint8_t count = (key_count > 6) ? 6 : key_count;
    if (keys && count > 0) {
        memcpy (&buf[2], keys, count);
    }

    return BLE_HID_RecordHidTxResult (
        HidDev_Report (HID_RPT_ID_KEY_IN, HID_REPORT_TYPE_INPUT, 8, buf));
}

int BLE_HID_SendMouseReport (uint8_t buttons, int8_t x, int8_t y, int8_t wheel) {
    if (!BLE_HID_IsConnected()) {
        return -1;
    }

    uint8_t buf[4];
    buf[0] = buttons;
    buf[1] = (uint8_t)x;
    buf[2] = (uint8_t)y;
    buf[3] = (uint8_t)wheel;

    return BLE_HID_RecordHidTxResult (
        HidDev_Report (HID_RPT_ID_MOUSE_IN, HID_REPORT_TYPE_INPUT, 4, buf));
}

int BLE_HID_SendConsumerReport (uint16_t key) {
    if (!BLE_HID_IsConnected()) {
        return -1;
    }

    uint8_t buf[2];
    buf[0] = LO_UINT16 (key);
    buf[1] = HI_UINT16 (key);

    return BLE_HID_RecordHidTxResult (
        HidDev_Report (HID_RPT_ID_CONSUMER_IN, HID_REPORT_TYPE_INPUT, 2, buf));
}

uint8_t BLE_HID_GetKeyboardLEDs (void) {
    return g_keyboard_leds;
}

/* ==================== 回调函数实现 ==================== */

static uint8_t BLE_HID_RptCallback (uint8_t id, uint8_t type, uint16_t uuid,
                                    uint8_t oper, uint16_t *pLen, uint8_t *pData) {
    uint8_t status = SUCCESS;

    if (oper == HID_DEV_OPER_WRITE) {
        // 写操作 - 处理 LED 输出报告
        if (uuid == REPORT_UUID && type == HID_REPORT_TYPE_OUTPUT) {
            if (*pLen >= 1) {
                g_keyboard_leds = pData[0];
                LOG_D (TAG, "LED=0x%02X", g_keyboard_leds);

                // 调用回调
                if (g_pCallbacks && g_pCallbacks->onLedReport) {
                    g_pCallbacks->onLedReport (g_keyboard_leds);
                }
            }
        }

        // 保存参数
        if (status == SUCCESS) {
            status = HidKbdMouse_SetParameter (id, type, uuid, *pLen, pData);
        }
    } else if (oper == HID_DEV_OPER_READ) {
        // 读操作
        status = HidKbdMouse_GetParameter (id, type, uuid, pLen, pData);
    } else if (oper == HID_DEV_OPER_ENABLE) {
        // 通知已启用
        LOG_D (TAG, "Report %d enabled", id);
    }

    return status;
}

static void BLE_HID_EvtCallback (uint8_t evt) {
    switch (evt) {
    case HID_DEV_SUSPEND_EVT:
        LOG_I (TAG, "Suspend");
        break;

    case HID_DEV_EXIT_SUSPEND_EVT:
        LOG_I (TAG, "Exit suspend");
        break;

    case HID_DEV_SET_BOOT_EVT:
        LOG_I (TAG, "Boot mode");
        break;

    case HID_DEV_SET_REPORT_EVT:
        LOG_I (TAG, "Report mode");
        break;

    default:
        break;
    }
}

static void BLE_HID_StateCallback (gapRole_States_t newState, gapRoleEvent_t *pEvent) {
    bool linkTerminated = false;
    uint8_t opcode = (pEvent != NULL) ? pEvent->gap.opcode : 0xFFu;

    /*
     * 断链可能发生在 CONNECTED（回到 WAITING）或 CONNECTED_ADV
     * （直接回到 ADVERTISING），因此先按事件做统一清理。
     */
    if (opcode == GAP_LINK_TERMINATED_EVENT &&
        g_conn_handle != GAP_CONNHANDLE_INIT) {
        BLE_HID_HandleLinkTerminated (pEvent->linkTerminate.reason);
        linkTerminated = true;
    }

    g_ble_state = newState;

    switch (newState & GAPROLE_STATE_ADV_MASK) {
    case GAPROLE_STARTED: {
        uint8_t ownAddr[6];
        GAPRole_GetParameter (GAPROLE_BD_ADDR, ownAddr);
        GAP_ConfigDeviceAddr (ADDRTYPE_STATIC, ownAddr);
        LOG_I (TAG, "Started, Addr=%02X:%02X:%02X:%02X:%02X:%02X",
               ownAddr[5], ownAddr[4], ownAddr[3],
               ownAddr[2], ownAddr[1], ownAddr[0]);
    } break;

    case GAPROLE_ADVERTISING:
        if (linkTerminated) {
            /*
             * CONNECTED_ADV 断链后，库直接进入 ADVERTISING 状态，但
             * AdvEnabled 已被清零。不能在 GAP 回调中立即恢复，否则
             * linkDB 的旧计数会让库选择不可连接广播。
             */
            if (g_auto_resume_advertising) {
                BLE_HID_ScheduleAdvRestore (BLE_ADV_RESTORE_DELAY_MS);
            } else {
                BK_GATT_ReportAdvState (false, false);
                LOG_I (TAG, "Advertising restart suppressed");
            }
        } else if (opcode == GAP_MAKE_DISCOVERABLE_DONE_EVENT) {
            LOG_I (TAG, "Advertising");
            BK_GATT_ReportAdvState (true, false);
        }
        break;

    case GAPROLE_CONNECTED:
    case GAPROLE_CONNECTED_ADV:
        if (opcode == GAP_LINK_ESTABLISHED_EVENT) {
            gapEstLinkReqEvent_t *event = (gapEstLinkReqEvent_t *)pEvent;
            g_conn_handle = event->connectionHandle;

            tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RESTORE_EVT);
            tmos_stop_task (bleHidTaskId, BLE_HID_ADV_RECOVERY_EVT);
            tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
            g_adv_restart_stage = 0u;
            g_adv_restore_attempts = 0u;
            g_security_req_attempts = 0u;
            g_beacon_active = false;
            BK_GATT_OnConnected (g_conn_handle);
            BK_GATT_SetConnectionCount (1, PERIPHERAL_MAX_CONNECTION);

            tmos_start_task (bleHidTaskId, BLE_HID_SECURITY_REQ_EVT, SECURITY_REQ_DELAY);
            // 延迟请求参数更新
            tmos_start_task (bleHidTaskId, BLE_HID_PARAM_UPDATE_EVT, PARAM_UPDATE_DELAY);

            LOG_I (TAG, "Connected, handle=%d", g_conn_handle);

            /*
             * Delay CONNECTED_ADV. Windows needs this interval for SMP and
             * HID service enumeration; immediately adding NONCONN_IND can
             * make the WCH stack miss security traffic and drop after ~8 s.
             */
            if (g_beacon_enabled) {
                g_beacon_resume_handle = g_conn_handle;
                tmos_start_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT,
                                 MS1_TO_SYSTEM_TIME (BLE_BEACON_RESUME_DELAY_MS));
                BK_GATT_ReportAdvState (false, false);
                LOG_I (TAG, "Beacon resume deferred %ums",
                       (unsigned)BLE_BEACON_RESUME_DELAY_MS);
            } else {
                g_beacon_resume_handle = GAP_CONNHANDLE_INIT;
                BK_GATT_ReportAdvState (false, false);
                LOG_I (TAG, "Beacon disabled");
            }
        } else if ((newState & GAPROLE_STATE_ADV_MASK) == GAPROLE_CONNECTED_ADV &&
                   opcode == GAP_MAKE_DISCOVERABLE_DONE_EVENT) {
            LOG_I (TAG, "Connected advertising");
            g_beacon_active = true;
            BK_GATT_ReportAdvState (true, true);
        }
        break;

    case GAPROLE_WAITING:
        tmos_stop_task (bleHidTaskId, BLE_HID_SECURITY_REQ_EVT);
        tmos_stop_task (bleHidTaskId, BLE_HID_BEACON_RESUME_EVT);
        g_beacon_resume_handle = GAP_CONNHANDLE_INIT;

        if (opcode == GAP_END_DISCOVERABLE_DONE_EVENT) {
            LOG_I (TAG, "Advertising timeout");
        }

        if (g_auto_resume_advertising) {
            BLE_HID_ScheduleAdvRestore (BLE_ADV_RESTORE_DELAY_MS);
        } else {
            BK_GATT_ReportAdvState (false, false);
            LOG_I (TAG, "Advertising restart suppressed");
        }
        break;

    case GAPROLE_ERROR:
        LOG_W (TAG, "Error %02X", opcode);
        break;

    default:
        break;
    }

    /* 外部回调由 BLE task 延后执行，避免 RGB/存储代码阻塞协议栈。 */
    BLE_HID_QueueAppState (newState);
}
