#include "ble_xfer.h"
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "esp_mac.h"
#include "nvs_flash.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

static const char *TAG = "BLE";

/* 8E1A000x-6B2D-4C3F-9A57-3D4E5F607182 (NimBLE 按小端字节序写) */
#define XFER_UUID(n) BLE_UUID128_INIT(0x82, 0x71, 0x60, 0x5F, 0x4E, 0x3D, 0x57, 0x9A, \
                                      0x3F, 0x4C, 0x2D, 0x6B, (n), 0x00, 0x1A, 0x8E)
static const ble_uuid128_t s_svc_uuid  = XFER_UUID(0x01);
static const ble_uuid128_t s_ctrl_uuid = XFER_UUID(0x02);
static const ble_uuid128_t s_data_uuid = XFER_UUID(0x03);
static const ble_uuid128_t s_info_uuid = XFER_UUID(0x04);

static uint8_t  s_own_addr_type;
static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static uint16_t s_ctrl_handle;
static uint8_t  s_rx[520];              /* 大于最大 ATT 负载 (MTU 517 - 3) */

static void start_advertising(void);

static int ctrl_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        uint8_t st[XFER_STATUS_LEN];
        xfer_get_status(st);
        return os_mbuf_append(ctxt->om, st, sizeof(st)) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, s_rx, sizeof(s_rx), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    return xfer_on_ctrl(s_rx, len);
}

static int data_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    uint16_t len = 0;
    if (ble_hs_mbuf_to_flat(ctxt->om, s_rx, sizeof(s_rx), &len) != 0) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    xfer_on_data(s_rx, len);
    return 0;
}

static int info_access(uint16_t conn, uint16_t attr, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    /* 比一个包长, 手机会分几次读; 协议栈按偏移取, 这里每次给出全文即可 */
    static char text[512];
    size_t n = device_info_text(text, sizeof(text));
    return os_mbuf_append(ctxt->om, text, n) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &s_svc_uuid.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = &s_ctrl_uuid.u,
                .access_cb = ctrl_access,
                .flags = BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
                .val_handle = &s_ctrl_handle,
            },
            {
                .uuid = &s_data_uuid.u,
                .access_cb = data_access,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = &s_info_uuid.u,
                .access_cb = info_access,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 }
        },
    },
    { 0 }
};

/*
 * 扫描响应: 设备名 + 厂商数据。厂商数据里是屏的当前状态, 手机不连接也能看到:
 *   公司编号 FF FF (测试用), 然后 11 字节:
 *   0 格式版本 = 2          1 低 4 位状态, 高 4 位错误码
 *   2 屏上是哪一张: 高 4 位模块, 低 4 位第几张, FF 表示没有
 *   3 正在刷屏时, 刷完会是哪一张 (编码同上), 否则 FF
 *   4-5 照片位图  6-7 壁纸位图
 *   8 位 0 有工牌, 位 1 有清单  9 清单项数  10 清单完成位图
 * 设备名 14 字符时正好用满 31 字节, 不能再加
 */
static int set_scan_rsp(void)
{
    struct ble_hs_adv_fields rsp = {0};
    uint8_t st[XFER_STATUS_LEN];
    static uint8_t mfg[13];

    xfer_get_status(st);
    mfg[0] = 0xFF;
    mfg[1] = 0xFF;
    mfg[2] = 2;
    mfg[3] = (st[0] & 0x0F) | (st[1] << 4);
    mfg[4] = st[6] == 0xFF ? 0xFF : (st[6] << 4) | (st[7] & 0x0F);
    mfg[5] = st[20] == 0xFF ? 0xFF : (st[20] << 4) | (st[21] & 0x0F);
    memcpy(mfg + 6, st + 8, 4);
    mfg[10] = (st[12] ? 1 : 0) | (st[13] ? 2 : 0);
    mfg[11] = st[14];
    mfg[12] = st[15];

    const char *name = ble_svc_gap_device_name();
    rsp.name = (const uint8_t *)name;
    rsp.name_len = strlen(name);
    rsp.name_is_complete = 1;
    rsp.mfg_data = mfg;
    rsp.mfg_data_len = sizeof(mfg);
    return ble_gap_adv_rsp_set_fields(&rsp);
}

bool ble_xfer_connected(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE;
}

void ble_xfer_notify_status(void)
{
    uint16_t conn = s_conn;
    if (conn == BLE_HS_CONN_HANDLE_NONE) {
        /* 没有手机连着: 把新状态放进广播, 附近的手机扫描就能看到 */
        if (ble_hs_synced()) {
            set_scan_rsp();
        }
        return;
    }
    uint8_t st[XFER_STATUS_LEN];
    xfer_get_status(st);
    struct os_mbuf *om = ble_hs_mbuf_from_flat(st, sizeof(st));
    if (om != NULL) {
        ble_gatts_notify_custom(conn, s_ctrl_handle, om);   /* 没订阅时协议栈自己丢弃 */
    }
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status != 0) {
            start_advertising();
            break;
        }
        s_conn = ev->connect.conn_handle;
        ESP_LOGI(TAG, "已连接");
        /* 请求 15~30 ms 连接间隔, 传图更快; 手机可能不采纳 */
        struct ble_gap_upd_params p = {
            .itvl_min = 12, .itvl_max = 24, .latency = 0, .supervision_timeout = 400,
        };
        ble_gap_update_params(s_conn, &p);
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "已断开, reason=%d", ev->disconnect.reason);
        s_conn = BLE_HS_CONN_HANDLE_NONE;
        xfer_on_disconnect();
        start_advertising();
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        start_advertising();
        break;
    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "MTU = %d", ev->mtu.value);
        break;
    default:
        break;
    }
    return 0;
}

static void start_advertising(void)
{
    /* 广播包: flags + 128 位服务 UUID; 扫描响应: 设备名 + 屏的状态 */
    struct ble_hs_adv_fields adv = {0};
    adv.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    adv.uuids128 = (ble_uuid128_t *)&s_svc_uuid;
    adv.num_uuids128 = 1;
    adv.uuids128_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&adv);
    if (rc == 0) {
        rc = set_scan_rsp();
    }
    struct ble_gap_adv_params params = {
        .conn_mode = BLE_GAP_CONN_MODE_UND,
        .disc_mode = BLE_GAP_DISC_MODE_GEN,
    };
    if (rc == 0) {
        rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &params, gap_event, NULL);
    }
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "开始广播失败 rc=%d", rc);
    }
}

static void on_sync(void)
{
    ble_hs_util_ensure_addr(0);
    ble_hs_id_infer_auto(0, &s_own_addr_type);

    uint8_t addr[6] = {0};
    char name[20];
    ble_hs_id_copy_addr(s_own_addr_type, addr, NULL);
    snprintf(name, sizeof(name), "EinkBadge-%02X%02X", addr[1], addr[0]);
    ble_svc_gap_device_name_set(name);
    ESP_LOGI(TAG, "开始广播, 设备名 %s", name);
    start_advertising();
}

static void host_task(void *arg)
{
    nimble_port_run();
    nimble_port_freertos_deinit();
}

void ble_xfer_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

#if CONFIG_BADGE_BT_MAC_OFFSET
    /* 调试: 换一个蓝牙地址, 让这块板子在手机上变成另一台设备。必须在蓝牙控制器初始化之前设 */
    uint8_t mac[6];
    ESP_ERROR_CHECK(esp_read_mac(mac, ESP_MAC_BT));
    mac[5] += CONFIG_BADGE_BT_MAC_OFFSET;
    ESP_ERROR_CHECK(esp_iface_mac_addr_set(mac, ESP_MAC_BT));
    ESP_LOGW(TAG, "蓝牙地址已偏移 %d: %02X:%02X:%02X:%02X:%02X:%02X", CONFIG_BADGE_BT_MAC_OFFSET,
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
#endif

    ESP_ERROR_CHECK(nimble_port_init());

    ble_hs_cfg.sync_cb = on_sync;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ESP_ERROR_CHECK(ble_gatts_count_cfg(s_svcs));
    ESP_ERROR_CHECK(ble_gatts_add_svcs(s_svcs));
    nimble_port_freertos_init(host_task);
}
