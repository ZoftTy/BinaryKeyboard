/********************************** (C) COPYRIGHT *******************************
 * File Name          : bk_gatt_service.h
 * Author             : MeowKJ
 * Version            : V1.0
 * Date               : 2026/12/12
 * Description        : 厂商自定义 GATT 事件服务接口
 *
 * 该服务只承载“用户显式配置”的事件，不暴露任何按键流或输入历史。
 *******************************************************************************/

#ifndef BK_GATT_SERVICE_H
#define BK_GATT_SERVICE_H

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>
#include <stdbool.h>

#include "bk_gatt_config.h"

/* ==================== 广播策略回调 ==================== */

/**
 * @brief 自定义服务通过该回调请求 BLE 层调整广播策略
 * @note  采用回调而非直接依赖 ble_hid，避免层级倒置。
 */
typedef struct
{
    /**
     * @brief 设置连接态路标广播
     * @param enable      true=连接时保持广播
     * @param interval625 广播间隔，单位 0.625ms
     * @return 0 成功
     */
    int (*setBeacon)(bool enable, uint16_t interval625);
} bk_adv_control_t;

/* ==================== 初始化 ==================== */

/**
 * @brief 注册自定义 GATT 服务与 TMOS 任务
 * @param advCtl 广播策略回调，可为 NULL
 * @note  必须在 GATTServApp 与 Bond Manager 初始化之后、
 *        且早于 GAPRole_PeripheralStartDevice 开始广播时调用。
 */
void BK_GATT_Init(const bk_adv_control_t *advCtl);

/**
 * @brief TMOS 事件处理入口（由 TMOS 调度）
 */
uint16_t BK_GATT_ProcessEvent(uint8_t taskId, uint16_t events);

/* ==================== 连接生命周期 ==================== */

/**
 * @brief 记录活动连接（用于 CCCD 查询与 Status）
 */
void BK_GATT_OnConnected(uint16_t connHandle);

/**
 * @brief 处理断链：清理该连接的 CCCD 与订阅状态
 */
void BK_GATT_OnDisconnected(uint16_t connHandle);

/**
 * @brief 由 BLE 层更新广播状态，用于填充 Status
 * @param enabled 是否正在广播
 * @param beacon  是否为连接态路标（不可连接）广播
 */
void BK_GATT_ReportAdvState(bool enabled, bool beacon);

/**
 * @brief 记录断链原因与次数
 * @param reason HCI/链路层终止原因
 */
void BK_GATT_ReportLinkDisconnected(uint8_t reason);

/**
 * @brief 记录广播恢复失败
 */
void BK_GATT_ReportAdvRestoreFailure(void);

/**
 * @brief 记录本次启动时的复位状态
 */
void BK_GATT_SetBootResetStatus(uint8_t resetStatus);

/**
 * @brief 接收复位保持字节中的断链诊断标记
 */
void BK_GATT_SetBootKeepMarker(uint8_t marker);

/**
 * @brief 记录 HID 通知发送结果，用于区分 HID 拥塞与自定义事件拥塞
 * @param status SUCCESS / blePending / 其它协议栈错误
 */
void BK_GATT_ReportHidTxResult(uint8_t status);

/**
 * @brief 由 BLE 层同步当前连接数与上限
 */
void BK_GATT_SetConnectionCount(uint8_t count, uint8_t maxCount);

/**
 * @brief 由模式管理器同步低功耗状态
 */
void BK_GATT_SetLightSleep(bool active);

/* ==================== 事件产生 ==================== */

/**
 * @brief 查询是否有客户端订阅了事件
 */
bool BK_GATT_IsSubscribed(void);

/**
 * @brief 查询页面是否已显式开启物理按键事件流
 */
bool BK_GATT_IsKeyEventStreamEnabled(void);

/**
 * @brief 查询是否有待发送事件（用于休眠门控）
 */
bool BK_GATT_HasPending(void);

/**
 * @brief 查询发送队列深度
 */
uint8_t BK_GATT_GetQueueDepth(void);

/**
 * @brief 查询当前是否正在发送
 */
bool BK_GATT_IsTxBusy(void);

/**
 * @brief 休眠门控：是否应阻止进入低功耗
 * @note  队列为空或已在 LIGHT 时返回 false；单条事件阻塞超过
 *        BK_EVT_SLEEP_BLOCK_MS 后也返回 false，避免长期不睡。
 */
bool BK_GATT_ShouldBlockSleep(void);

/**
 * @brief 主动推送一条 DEVICE_STATUS
 * @return 0 已入队，-1 未订阅或队列已满
 */
int BK_GATT_EmitDeviceStatus(void);

/**
 * @brief 层切换事件
 */
int BK_GATT_EmitLayerChanged(uint8_t oldLayer, uint8_t newLayer);

/**
 * @brief 低电量事件
 */
int BK_GATT_EmitBatteryLow(uint8_t level);

/**
 * @brief 推送一条物理按键事件（仅在事件流开启且有订阅者时产生）
 * @param keyId      普通/旋钮虚拟键索引；FN 使用 0x80 + id
 * @param state      bk_key_event_state_t
 * @param actionType 映射动作类型
 * @param modifier   动作修饰/操作字段
 * @param param1     动作参数 1
 * @param param2     动作参数 2
 * @return 0 已入队，-1 未订阅/队列满，-2 事件流未开启
 */
int BK_GATT_EmitKeyEvent(uint8_t keyId, uint8_t state,
                         uint8_t actionType, uint8_t modifier,
                         uint8_t param1, uint8_t param2);

/**
 * @brief 通用事件入队
 * @param type    事件类型
 * @param payload 负载，可为 NULL
 * @param len     负载长度，<= BK_EVT_MAX_PAYLOAD
 * @return 0 已入队，-1 未订阅/队列满/参数错误
 */
int BK_GATT_EmitEvent(uint8_t type, const uint8_t *payload, uint8_t len);

#ifdef __cplusplus
}
#endif

#endif /* BK_GATT_SERVICE_H */
