/*
 * 设备信息: 通过 BLE 的 INFO 特征读出, 一行一项 "键=值", UTF-8 文本。
 * 以后要加项目直接加一行, 旧版 App 会忽略不认识的键。
 */
#include <stdio.h>
#include <string.h>
#include "esp_app_desc.h"
#include "esp_chip_info.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "driver/gpio.h"
#include "epd.h"
#include "ble_xfer.h"

static const char *TAG = "INFO";

#define HW_VERSION      "ESP32-C5-LCD-3R7 V1.0"     /* 原理图 esp32-c5-lcd_3r7_v1p0 */
#define PANEL_NAME      "HINK-T037A02 480x720 E6"
#define PROTOCOL_VER    "1.1"
#define PIN_VBAT_DET    GPIO_NUM_2                  /* VBAT 经 1M/1M 分压 */

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static adc_channel_t s_chan;
static bool s_adc_ok;

void device_info_init(void)
{
    adc_unit_t unit;

    if (adc_oneshot_io_to_channel(PIN_VBAT_DET, &unit, &s_chan) != ESP_OK) {
        ESP_LOGW(TAG, "VBAT_DET 引脚不是 ADC 引脚, 不测电压");
        return;
    }
    adc_oneshot_unit_init_cfg_t ucfg = { .unit_id = unit };
    adc_oneshot_chan_cfg_t ccfg = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    if (adc_oneshot_new_unit(&ucfg, &s_adc) != ESP_OK ||
        adc_oneshot_config_channel(s_adc, s_chan, &ccfg) != ESP_OK) {
        ESP_LOGW(TAG, "ADC 初始化失败, 不测电压");
        return;
    }
    adc_cali_curve_fitting_config_t cal = {
        .unit_id = unit, .chan = s_chan, .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT,
    };
    if (adc_cali_create_scheme_curve_fitting(&cal, &s_cali) != ESP_OK) {
        s_cali = NULL;                              /* 没有校准数据: 下面不报电压, 免得给出不准的数 */
    }
    s_adc_ok = true;
}

/* 供电电压, 毫伏。测不了返回 -1。接着 USB 时测到的是 USB 经二极管后的电压, 不是电池电压 */
static int read_supply_mv(void)
{
    if (!s_adc_ok || s_cali == NULL) {
        return -1;
    }
    int sum = 0, n = 0;
    for (int i = 0; i < 8; i++) {
        int raw, mv;
        if (adc_oneshot_read(s_adc, s_chan, &raw) == ESP_OK &&
            adc_cali_raw_to_voltage(s_cali, raw, &mv) == ESP_OK) {
            sum += mv;
            n++;
        }
    }
    return n ? sum / n * 2 : -1;                    /* 分压比 1/2 */
}

static const char *reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:       return "watchdog";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_JTAG:      return "jtag";
    case ESP_RST_EXT:       return "external";
    default:                return "unknown";
    }
}

size_t device_info_text(char *out, size_t size)
{
    const esp_app_desc_t *app = esp_app_get_description();
    esp_chip_info_t chip;
    uint8_t bt[8] = {0}, base[8] = {0};            /* 留 8 字节: 这颗芯片带 802.15.4, 有的地址类型是 8 字节 */
    uint32_t flash = 0;
    const esp_partition_t *img = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "image");

    esp_chip_info(&chip);
    esp_read_mac(bt, ESP_MAC_BT);                   /* 实际在用的蓝牙地址 (可能被调试偏移改过) */
    esp_read_mac(base, ESP_MAC_BASE);               /* 芯片出厂的 6 字节基地址, 用来做序列号 */
    esp_flash_get_size(NULL, &flash);

    int n = snprintf(out, size,
        "fw=%s\n"
        "build=%s %s\n"
        "idf=%s\n"
        "proto=%s\n"
        "hw=%s\n"
        "chip=%s\n"
        "chip_rev=%d.%d\n"
        "cores=%d\n"
        "panel=%s\n"
        "sn=EB%02X%02X%02X%02X%02X%02X\n"
        "mac=%02X:%02X:%02X:%02X:%02X:%02X\n"
        "mac_factory=%02X:%02X:%02X:%02X:%02X:%02X\n"
        "flash=%u\n"
        "img_part=%u\n"
        "frame=%d\n"
        "heap_free=%u\n"
        "heap_min=%u\n"
        "heap_total=%u\n"
        "uptime=%u\n"
        "reset=%s\n"
        "supply_mv=%d\n",
        app->version, app->date, app->time, esp_get_idf_version(), PROTOCOL_VER, HW_VERSION,
        CONFIG_IDF_TARGET, chip.revision / 100, chip.revision % 100, chip.cores, PANEL_NAME,
        base[0], base[1], base[2], base[3], base[4], base[5],
        bt[0], bt[1], bt[2], bt[3], bt[4], bt[5],
        base[0], base[1], base[2], base[3], base[4], base[5],
        (unsigned)flash, (unsigned)(img ? img->size : 0), EPD_FRAME_BYTES,
        (unsigned)esp_get_free_heap_size(), (unsigned)esp_get_minimum_free_heap_size(),
        (unsigned)heap_caps_get_total_size(MALLOC_CAP_DEFAULT),
        (unsigned)(esp_timer_get_time() / 1000000), reset_reason(), read_supply_mv());

    if (n < 0) {
        return 0;
    }
    return (size_t)n < size ? (size_t)n : size - 1;
}
