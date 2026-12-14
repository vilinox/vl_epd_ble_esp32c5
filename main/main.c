/*
 * ESP32-C5 + HINK-T037A02: 通过 BLE 接收内容并显示到墨水屏
 *
 * 四个模块, 存的东西不一样:
 *   0 照片   最多 10 张, 每张一帧
 *   1 壁纸   最多 10 张, 每张一帧
 *   2 工牌   1 张
 *   3 清单   1 张底图 + 勾选状态 (见 todo_draw.c)
 *
 * 按键 (实物上三个, 按开关串联的电阻定义):
 *   K1 = R18 (原理图 KEY3, GPIO4)   K2 = R17 (KEY2, GPIO1)   K3 = R16 (BOOT, GPIO28)
 *   各对应一个模块, 哪个键对应哪个模块可以在 App 的"设备信息"里改 (默认 照片 壁纸 工牌)。
 *   屏上不是这个模块时: 切过去。已经是这个模块时: 照片/壁纸 换下一张, 清单 勾掉下一项
 *   K3 长按 5 秒: 恢复出厂演示内容。K3 接的是 BOOT 脚, 上电瞬间按住会进下载模式
 *
 * 出厂演示内容: defaults 分区里放着一套默认的照片、壁纸、工牌和清单 (见 ../defaults/manifest.json)。
 * 第一次开机时自动装进四个模块, 所以不连手机也能用三个按键演示全部功能。
 *
 * 语言: 固件自己不画文字, 有语言之分的只有出厂内容里的工牌和清单 (各有英文、中文两份)。
 * 默认英文; App 是中文时连上后用 LANG 命令改成中文, 其他语言的 App 改回英文。
 *
 * 协议见 ../PROTOCOL.md。擦除和刷屏在 worker 任务里做, 不阻塞 BLE。
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "epd.h"
#include "ble_xfer.h"
#include <sys/time.h>
#include <time.h>
#include "todo_draw.h"
#include "clock_draw.h"

static const char *TAG = "APP";

/* ---------------- 模块和存储布局 ---------------- */

/* 前四个模块存图; 时钟不存图, 画面由固件按当前时间画 (见 clock_draw.c), 所以排在 MOD_COUNT 之后 */
enum { MOD_PHOTO, MOD_WALL, MOD_BADGE, MOD_TODO, MOD_COUNT, MOD_CLOCK = MOD_COUNT, MOD_TOTAL };
#define MOD_NONE    0xFF

static const uint8_t s_cap[MOD_COUNT]  = { 10, 10, 1, 1 };      /* 每个模块能存几帧 */
static const uint8_t s_base[MOD_COUNT] = { 0, 10, 20, 21 };     /* 模块的第一帧在第几槽 */
#define SLOT_COUNT  22
#define SLOT_SIZE   0x2C000             /* 180224, 4KB 对齐, 放得下一帧 172800 */

#define PIN_KEY_1       GPIO_NUM_4      /* R18, 原理图网络 KEY3 */
#define PIN_KEY_2       GPIO_NUM_1      /* R17, 原理图网络 KEY2 */
#define PIN_KEY_3       GPIO_NUM_28     /* R16, 原理图网络 BOOT */
#define KEY_COUNT       3
#define RESTORE_WARN_MS 1000            /* K3 按住这么久亮红灯, 提示再按下去会恢复出厂内容 */
#define RESTORE_HOLD_MS 5000            /* K3 按住这么久: 恢复出厂演示内容 */

/* defaults 分区的格式, 由 tools/make_defaults.py 生成 */
#define DEFAULTS_HEADER 256
#define DEFAULTS_MAGIC  0x46444245      /* "EBDF" */
#define DEFAULTS_VER    2
#define DEFAULTS_TODO   8               /* 清单状态数据: 英文的在这里, 中文的紧跟其后, 各 18 字节 */
#define DEFAULTS_TODO_LEN 18
#define DEFAULTS_DIR    48              /* 目录从这里开始, 每条 8 字节 */
#define DEFAULTS_MAX    ((DEFAULTS_HEADER - 4 - DEFAULTS_DIR) / 8)

enum { LANG_EN, LANG_ZH, LANG_COUNT };  /* 出厂内容的语言。目录里的语言字节: 0 不分语言, 否则是这个值加 1 */

enum { ST_IDLE, ST_PREPARING, ST_RECEIVING, ST_REFRESHING, ST_DONE, ST_ERROR };
enum { ERR_NONE, ERR_LENGTH, ERR_CRC, ERR_FLASH, ERR_DISPLAY };
enum { CMD_START = 0x01, CMD_END = 0x02, CMD_CANCEL = 0x03, CMD_SHOW = 0x04, CMD_DELETE = 0x05, CMD_TODO = 0x06,
       CMD_KEYS = 0x07, CMD_TIME = 0x08, CMD_LANG = 0x09 };
enum { EV_ERASE, EV_COMMIT, EV_SHOW, EV_DEFAULTS, EV_LANG };

typedef struct {
    uint8_t type;
    uint8_t mod;
    uint8_t idx;
    uint8_t show;       /* EV_COMMIT: 校验通过后是否刷到屏上 */
} event_t;

/* 存在 NVS 里的目录。改结构时换一个 magic, 旧数据就自动作废 */
#define STORE_MAGIC 0x45423032          /* "EB02" */
typedef struct {
    uint32_t magic;
    uint32_t valid;                     /* 位图: 第 n 位为 1 表示第 n 槽有图 */
    uint32_t crc[SLOT_COUNT];
    uint8_t  cur_mod;                   /* 屏上显示的模块, MOD_NONE 表示没有 */
    uint8_t  cur_idx[MOD_COUNT];        /* 每个模块上次显示的是第几张 */
    todo_meta_t todo;
} store_t;

static store_t s_store;
static uint8_t s_keymap[KEY_COUNT] = { MOD_PHOTO, MOD_WALL, MOD_BADGE };    /* K1 K2 K3 各对应哪个模块 */
static volatile uint8_t  s_state = ST_IDLE;
static volatile uint8_t  s_err = ERR_NONE;
static volatile uint32_t s_received;
static uint32_t s_total;
static uint32_t s_crc;
static uint8_t  s_rx_mod, s_rx_idx;     /* 正在接收的位置 */
static volatile uint8_t s_target_mod = MOD_NONE, s_target_idx;     /* 正在刷的是哪一张 (刷完屏上就是它) */
static const esp_partition_t *s_part;
static const esp_partition_t *s_defaults;       /* 出厂演示内容, 没有这个分区也能正常用 */
static uint32_t s_def_valid;                    /* defaults 分区里有哪些槽的内容 (按当前语言) */
static uint32_t s_def_crc[SLOT_COUNT];          /* 以及它们的 CRC, 用来判断某个槽现在是不是还是出厂内容 */
static volatile uint8_t s_lang = LANG_EN;       /* 出厂内容现在用的语言 */
static volatile uint8_t s_lang_want = LANG_EN;  /* 手机要求的语言; 和 s_lang 不同时, 等不忙了由 worker 去换 */
static QueueHandle_t s_evq;

static uint32_t get_le32(const uint8_t *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24);
}

static int slot_of(uint8_t mod, uint8_t idx)
{
    return s_base[mod] + idx;
}

static bool pos_ok(uint8_t mod, uint8_t idx)
{
    return mod < MOD_COUNT && idx < s_cap[mod];
}

static bool has(uint8_t mod, uint8_t idx)
{
    return pos_ok(mod, idx) && (s_store.valid >> slot_of(mod, idx) & 1);
}

/* 模块里哪几张有图, 位图 */
static uint16_t mod_mask(uint8_t mod)
{
    return (s_store.valid >> s_base[mod]) & ((1u << s_cap[mod]) - 1);
}

/* 从 idx 之后找下一张有图的 (循环), 没有返回 -1。from = -1 表示从头找 */
static int next_in(uint8_t mod, int from)
{
    for (int k = 1; k <= s_cap[mod]; k++) {
        int i = (from + k + s_cap[mod]) % s_cap[mod];
        if (has(mod, i)) {
            return i;
        }
    }
    return -1;
}

/* ---------------- 时钟 ---------------- */

#define CLOCK_LEAD_S    31              /* 刷一次屏实测 30.4 秒, 所以提前这么久开始刷下一分钟的画面 */

static volatile bool s_time_set;        /* 手机对过时了。掉电后要重新对 */
static volatile uint32_t s_last_cmd_ms;  /* 手机最近一次发命令的时间。手机正在操作时, 时钟先不抢着刷屏 */
static volatile int32_t s_clock_shown = -1;     /* 屏上显示的是哪一分钟 (从 1970 年起的分钟数), -1 表示没有 */

/* 现在开始刷的话, 刷完时是哪一分钟 */
static int32_t clock_target_minute(void)
{
    return (int32_t)((time(NULL) + CLOCK_LEAD_S) / 60);
}

static bool is_busy(void)
{
    return s_state == ST_PREPARING || s_state == ST_REFRESHING;
}

/* ---------------- 目录: 存在 NVS 里 ---------------- */

/* 返回 false 表示 NVS 里没有目录, 也就是第一次开机 (或换了目录结构) */
static bool store_load(void)
{
    nvs_handle_t h;
    size_t n = sizeof(s_store);

    memset(&s_store, 0, sizeof(s_store));
    if (nvs_open("badge", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "store", &s_store, &n) != ESP_OK || n != sizeof(s_store) ||
            s_store.magic != STORE_MAGIC) {
            memset(&s_store, 0, sizeof(s_store));
        }
        nvs_close(h);
    }
    if (s_store.magic != STORE_MAGIC) {
        s_store.magic = STORE_MAGIC;
        s_store.cur_mod = MOD_NONE;
        return false;
    }
    return true;
}

static void store_save(void)
{
    nvs_handle_t h;
    if (nvs_open("badge", NVS_READWRITE, &h) != ESP_OK) {
        ESP_LOGE(TAG, "NVS 打不开, 目录没保存");
        return;
    }
    nvs_set_blob(h, "store", &s_store, sizeof(s_store));
    nvs_commit(h);
    nvs_close(h);
}

/* 按键对应的模块单独存一项, 不放进 store_t: 恢复出厂内容时不清它 */
static bool keymap_ok(const uint8_t *m)
{
    for (int i = 0; i < KEY_COUNT; i++) {
        if (m[i] >= MOD_TOTAL) {
            return false;
        }
        for (int j = 0; j < i; j++) {
            if (m[j] == m[i]) {
                return false;                   /* 三个键要对应三个不同的模块 */
            }
        }
    }
    return true;
}

static void keymap_load(void)
{
    nvs_handle_t h;
    uint8_t m[KEY_COUNT];
    size_t n = sizeof(m);

    if (nvs_open("badge", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_blob(h, "keys", m, &n) == ESP_OK && n == sizeof(m) && keymap_ok(m)) {
            memcpy(s_keymap, m, sizeof(m));
        }
        nvs_close(h);
    }
}

static void keymap_save(void)
{
    nvs_handle_t h;
    if (nvs_open("badge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_blob(h, "keys", s_keymap, sizeof(s_keymap));
        nvs_commit(h);
        nvs_close(h);
    }
}

/* 语言也单独存一项: 恢复出厂内容时不变, 装回来的是当前语言的那一份 */
static void lang_load(void)
{
    nvs_handle_t h;
    uint8_t v = LANG_EN;

    if (nvs_open("badge", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "lang", &v) != ESP_OK || v >= LANG_COUNT) {
            v = LANG_EN;
        }
        nvs_close(h);
    }
    s_lang = s_lang_want = v;
}

static void lang_save(void)
{
    nvs_handle_t h;
    if (nvs_open("badge", NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, "lang", s_lang);
        nvs_commit(h);
        nvs_close(h);
    }
}

/* ---------------- 状态和指示灯 ---------------- */

/*
 * RGB 灯当设备状态灯用。所有地方只改状态, 由 led_task 统一决定灯怎么亮。
 * 从上到下优先级递减:
 *
 *   状态                    灯
 *   K3 按住超过 1 秒        红 常亮      再按住就恢复出厂内容
 *   按键无效                红 闪一下
 *   出错                    红 每 1.5 秒连闪两下, 直到下一次操作
 *   擦除 / 装入出厂内容     黄 快闪
 *   正在收图                蓝 快闪
 *   正在刷屏                白 快闪
 *   刚完成                  绿 常亮 3 秒
 *   待机, 手机已连接        绿 每 3 秒闪一下
 *   待机, 手机未连接        蓝 每 3 秒闪一下
 */
#define LED_DONE_MS     3000
#define LED_IDLE_MS     3000            /* 待机时多久闪一下 */
#define LED_IDLE_ON_MS  80

static volatile bool     s_restore_warn;    /* K3 已按住超过 1 秒 */
static volatile uint32_t s_reject_until;    /* 按键无效的红灯亮到什么时候 (ms) */
static volatile uint32_t s_done_at;         /* 最近一次完成的时间 (ms) */

static uint32_t now_ms(void)
{
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static void led_task(void *arg)
{
    while (1) {
        uint32_t t = now_ms();
        bool r = false, g = false, b = false, on = true;
        uint8_t state = s_state;

        if (state == ST_DONE && t - s_done_at >= LED_DONE_MS) {
            state = ST_IDLE;
        }
        if (s_restore_warn || t < s_reject_until) {
            r = true;
        } else if (state == ST_ERROR) {
            r = true;
            on = t % 1500 < 100 || (t % 1500 >= 200 && t % 1500 < 300);
        } else if (state == ST_PREPARING) {
            r = g = true;
            on = t % 250 < 125;
        } else if (state == ST_RECEIVING) {
            b = true;
            on = t % 250 < 125;
        } else if (state == ST_REFRESHING) {
            r = g = b = true;
            on = t % 250 < 125;
        } else if (state == ST_DONE) {
            g = true;
        } else {
            g = ble_xfer_connected();
            b = !g;
            on = t % LED_IDLE_MS < LED_IDLE_ON_MS;
        }
        epd_led(on && r, on && g, on && b);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static void set_state(uint8_t state, uint8_t err)
{
    s_err = err;
    if (state == ST_DONE) {
        s_done_at = now_ms();
    }
    s_state = state;
    ESP_LOGI(TAG, "状态 %d, 错误 %d, 已收 %u, 当前 模块 %d 第 %d 张", state, err, (unsigned)s_received,
             s_store.cur_mod, s_store.cur_mod < MOD_COUNT ? s_store.cur_idx[s_store.cur_mod] : 0);
    ble_xfer_notify_status();
}

void xfer_get_status(uint8_t out[XFER_STATUS_LEN])
{
    uint32_t n = s_received;
    uint16_t photo = mod_mask(MOD_PHOTO), wall = mod_mask(MOD_WALL);
    uint8_t cur = s_store.cur_mod;

    memset(out, 0, XFER_STATUS_LEN);
    out[0] = s_state;
    out[1] = s_err;
    out[2] = n & 0xFF;
    out[3] = (n >> 8) & 0xFF;
    out[4] = (n >> 16) & 0xFF;
    out[5] = (n >> 24) & 0xFF;
    out[6] = cur;
    out[7] = cur < MOD_COUNT ? s_store.cur_idx[cur] : 0;
    out[8] = photo & 0xFF;
    out[9] = photo >> 8;
    out[10] = wall & 0xFF;
    out[11] = wall >> 8;
    out[12] = has(MOD_BADGE, 0);
    out[13] = has(MOD_TODO, 0);
    out[14] = s_store.todo.count;
    out[15] = s_store.todo.done;

    /* 哪些槽里还是出厂内容 (CRC 和 defaults 分区里的一样)。App 据此显示它内置的同一套图 */
    uint32_t factory = 0;
    for (int slot = 0; slot < SLOT_COUNT; slot++) {
        if ((s_store.valid & s_def_valid) >> slot & 1 && s_store.crc[slot] == s_def_crc[slot]) {
            factory |= 1u << slot;
        }
    }
    out[16] = factory & 0xFF;
    out[17] = (factory >> 8) & 0xFF;
    out[18] = (factory >> 16) & 0xFF;
    out[19] = (factory >> 24) & 0xFF;

    /* 正在刷屏时: 刷完之后屏上会是哪一张。App 据此提前显示结果 */
    bool refreshing = s_state == ST_REFRESHING && s_target_mod < MOD_TOTAL;
    out[20] = refreshing ? s_target_mod : MOD_NONE;
    out[21] = refreshing ? s_target_idx : 0;
    memcpy(out + 22, s_keymap, KEY_COUNT);      /* K1 K2 K3 各对应哪个模块 */
    out[25] = (s_time_set ? 1 : 0) |            /* 位 0: 时间对过了, 时钟可以用 */
              (s_lang == LANG_ZH ? 2 : 0);      /* 位 1: 出厂内容的语言是中文 */
}

static void post(uint8_t type, uint8_t mod, uint8_t idx, uint8_t show)
{
    event_t ev = { .type = type, .mod = mod, .idx = idx, .show = show };
    xQueueSend(s_evq, &ev, 0);
}

/* 开始把某一张刷到屏上 (调用前已确认不忙) */
static void request_show(uint8_t mod, uint8_t idx)
{
    s_received = 0;
    s_target_mod = mod;
    s_target_idx = idx;
    set_state(ST_REFRESHING, ERR_NONE);
    post(EV_SHOW, mod, idx, 1);
}

/* ---------------- BLE 回调 (NimBLE host 任务) ---------------- */

int xfer_on_ctrl(const uint8_t *buf, size_t len)
{
    if (len < 1) {
        return XFER_ATT_BAD_CMD;
    }
    s_last_cmd_ms = now_ms();
    switch (buf[0]) {
    case CMD_START:
        /* 01 总长度(4) CRC32(4) 模块(1) 第几张(1) */
        if (len != 11 || !pos_ok(buf[9], buf[10])) {
            return XFER_ATT_BAD_CMD;
        }
        if (is_busy()) {
            return XFER_ATT_BUSY;
        }
        s_received = 0;
        s_total = get_le32(buf + 1);
        s_crc = get_le32(buf + 5);
        s_rx_mod = buf[9];
        s_rx_idx = buf[10];
        if (s_total != EPD_FRAME_BYTES) {
            set_state(ST_ERROR, ERR_LENGTH);
            return 0;
        }
        set_state(ST_PREPARING, ERR_NONE);
        post(EV_ERASE, s_rx_mod, s_rx_idx, 0);
        return 0;
    case CMD_END:
        /* 02 [是否显示(1), 省略时为显示] */
        if (len != 1 && len != 2) {
            return XFER_ATT_BAD_CMD;
        }
        if (s_state != ST_RECEIVING) {
            return XFER_ATT_BAD_STATE;
        }
        if (s_received != s_total) {
            set_state(ST_ERROR, ERR_LENGTH);
            return 0;
        }
        s_target_mod = (len == 2 && !buf[1]) ? MOD_NONE : s_rx_mod;     /* 只存不刷屏的没有目标 */
        s_target_idx = s_rx_idx;
        set_state(ST_REFRESHING, ERR_NONE);
        post(EV_COMMIT, s_rx_mod, s_rx_idx, len == 2 ? buf[1] : 1);
        return 0;
    case CMD_CANCEL:
        if (is_busy()) {
            return XFER_ATT_BUSY;
        }
        s_received = 0;
        set_state(ST_IDLE, ERR_NONE);
        return 0;
    case CMD_SHOW:
        /* 04 模块(1) 第几张(1) */
        if (len != 3 || !(pos_ok(buf[1], buf[2]) || (buf[1] == MOD_CLOCK && buf[2] == 0))) {
            return XFER_ATT_BAD_CMD;
        }
        if (is_busy()) {
            return XFER_ATT_BUSY;
        }
        if (s_state == ST_RECEIVING) {
            return XFER_ATT_BAD_STATE;
        }
        if (buf[1] == MOD_CLOCK ? !s_time_set : !has(buf[1], buf[2])) {
            return XFER_ATT_EMPTY;              /* 时钟: 还没对过时 */
        }
        request_show(buf[1], buf[2]);
        return 0;
    case CMD_DELETE:
        /* 05 模块(1) 第几张(1)。只改目录, 不擦 Flash, 也不动屏上的画面 */
        if (len != 3 || !pos_ok(buf[1], buf[2])) {
            return XFER_ATT_BAD_CMD;
        }
        if (is_busy() || s_state == ST_RECEIVING) {
            return XFER_ATT_BUSY;
        }
        if (!has(buf[1], buf[2])) {
            return XFER_ATT_EMPTY;
        }
        s_store.valid &= ~(1u << slot_of(buf[1], buf[2]));
        if (s_store.cur_mod == buf[1] && s_store.cur_idx[buf[1]] == buf[2]) {
            s_store.cur_mod = MOD_NONE;         /* 屏上还是它, 但已经不在目录里了 */
        }
        store_save();
        ble_xfer_notify_status();
        return 0;
    case CMD_TODO: {
        /* 06 项数(1) 完成位图(1) 是否刷屏(1) 每项文字宽度(8 x 2) */
        if (len != 4 + 2 * TODO_MAX_ITEMS || buf[1] > TODO_MAX_ITEMS) {
            return XFER_ATT_BAD_CMD;
        }
        if (is_busy()) {
            return XFER_ATT_BUSY;
        }
        s_store.todo.count = buf[1];
        s_store.todo.done = buf[2];
        for (int i = 0; i < TODO_MAX_ITEMS; i++) {
            s_store.todo.width[i] = buf[4 + 2 * i] | (buf[5 + 2 * i] << 8);
        }
        store_save();
        if (buf[3] && s_state != ST_RECEIVING && has(MOD_TODO, 0)) {
            request_show(MOD_TODO, 0);
        } else {
            ble_xfer_notify_status();
        }
        return 0;
    }
    case CMD_TIME: {
        /* 08 当地时间(4): 从 1970-01-01 00:00 起的秒数, 已经加上时区, 固件不管时区 */
        if (len != 5) {
            return XFER_ATT_BAD_CMD;
        }
        struct timeval tv = { .tv_sec = get_le32(buf + 1) };
        int32_t diff = (int32_t)(tv.tv_sec - time(NULL));
        settimeofday(&tv, NULL);
        if (!s_time_set || diff > 2 || diff < -2) {
            s_clock_shown = -1;                 /* 时间变了, 屏上是时钟的话马上重画; 手机每次连上都会对时, 没变就不动 */
        }
        s_time_set = true;
        ble_xfer_notify_status();
        return 0;
    }
    case CMD_LANG:
        /* 09 语言(1): 0 英文, 1 中文。什么时候都收; 真正换内容要等不忙, 由 key_task 发起 */
        if (len != 2 || buf[1] >= LANG_COUNT) {
            return XFER_ATT_BAD_CMD;
        }
        s_lang_want = buf[1];
        return 0;
    case CMD_KEYS:
        /* 07 K1 的模块(1) K2 的模块(1) K3 的模块(1), 三个要互不相同 */
        if (len != 1 + KEY_COUNT || !keymap_ok(buf + 1)) {
            return XFER_ATT_BAD_CMD;
        }
        memcpy(s_keymap, buf + 1, KEY_COUNT);
        keymap_save();
        ble_xfer_notify_status();
        return 0;
    default:
        return XFER_ATT_BAD_CMD;
    }
}

void xfer_on_data(const uint8_t *buf, size_t len)
{
    if (s_state != ST_RECEIVING || len == 0) {
        return;
    }
    if (s_received + len > s_total) {
        set_state(ST_ERROR, ERR_LENGTH);
        return;
    }
    uint32_t off = slot_of(s_rx_mod, s_rx_idx) * SLOT_SIZE + s_received;
    if (esp_partition_write(s_part, off, buf, len) != ESP_OK) {
        set_state(ST_ERROR, ERR_FLASH);
        return;
    }
    s_received += len;
}

void xfer_on_disconnect(void)
{
    /* 传到一半断开: 丢弃。擦除中的由 worker 擦完后自己回到空闲 */
    if (s_state == ST_RECEIVING) {
        s_received = 0;
        set_state(ST_IDLE, ERR_NONE);
    }
}

/* ---------------- worker 任务 ---------------- */

static void do_erase(uint8_t mod, uint8_t idx)
{
    /* 先把这一张标成空并落盘, 这样中途断电不会留下"目录说有图但数据是半截"的情况 */
    s_store.valid &= ~(1u << slot_of(mod, idx));
    if (s_store.cur_mod == mod && s_store.cur_idx[mod] == idx) {
        s_store.cur_mod = MOD_NONE;
    }
    store_save();

    esp_err_t err = esp_partition_erase_range(s_part, slot_of(mod, idx) * SLOT_SIZE, SLOT_SIZE);
    if (err != ESP_OK) {
        set_state(ST_ERROR, ERR_FLASH);
    } else if (!ble_xfer_connected()) {
        set_state(ST_IDLE, ERR_NONE);
    } else {
        set_state(ST_RECEIVING, ERR_NONE);
    }
}

/* 校验一张图, 需要的话刷到屏上。fresh: 刚收完, 用 START 里给的 CRC, 通过后记入目录 */
/* 把时钟刷到屏上。画的是刷完那一刻的时间 */
static void do_show_clock(void)
{
    static clock_view_t view;
    int32_t minute = clock_target_minute();
    time_t t = (time_t)minute * 60;
    struct tm tm;

    gmtime_r(&t, &tm);                          /* 系统时间里存的就是当地时间 */
    view.valid = s_time_set;
    view.hour = tm.tm_hour;
    view.min = tm.tm_min;
    view.year = tm.tm_year + 1900;
    view.mon = tm.tm_mon + 1;
    view.day = tm.tm_mday;
    view.wday = (tm.tm_wday + 6) % 7;           /* tm_wday 0 是周日; 这里 0 是周一 */

    bool ok = epd_show(clock_line, &view);
    if (ok) {
        s_clock_shown = minute;
        if (s_store.cur_mod != MOD_CLOCK) {     /* 每分钟都刷, 不要每次都写 NVS */
            s_store.cur_mod = MOD_CLOCK;
            store_save();
        }
    }
    set_state(ok ? ST_DONE : ST_ERROR, ok ? ERR_NONE : ERR_DISPLAY);
}

static void do_show(uint8_t mod, uint8_t idx, bool fresh, bool show)
{
    if (mod == MOD_CLOCK) {
        do_show_clock();
        return;
    }

    const void *ptr = NULL;
    esp_partition_mmap_handle_t h;
    int slot = slot_of(mod, idx);
    uint32_t expect = fresh ? s_crc : s_store.crc[slot];

    if (esp_partition_mmap(s_part, slot * SLOT_SIZE, EPD_FRAME_BYTES, ESP_PARTITION_MMAP_DATA, &ptr, &h) != ESP_OK) {
        set_state(ST_ERROR, ERR_FLASH);
        return;
    }
    uint32_t crc = esp_rom_crc32_le(0, ptr, EPD_FRAME_BYTES);
    if (crc != expect) {
        ESP_LOGE(TAG, "槽 %d CRC 不符: 算出 %08x, 期望 %08x", slot, (unsigned)crc, (unsigned)expect);
        set_state(ST_ERROR, ERR_CRC);
    } else {
        if (fresh) {
            s_store.valid |= 1u << slot;
            s_store.crc[slot] = crc;
            store_save();
        }
        bool ok = true;
        if (show) {
            if (mod == MOD_TODO) {
                static todo_view_t view;
                view.base = ptr;
                view.meta = s_store.todo;
                ok = epd_show(todo_line, &view);
            } else {
                ok = epd_show_frame(ptr);
            }
            if (ok) {
                s_store.cur_mod = mod;
                s_store.cur_idx[mod] = idx;
                store_save();
            }
        }
        set_state(ok ? ST_DONE : ST_ERROR, ok ? ERR_NONE : ERR_DISPLAY);
    }
    esp_partition_munmap(h);
}

/* 读 defaults 分区的目录。成功返回帧数并把目录留在 head 里, 分区不存在或内容不对返回 -1 */
static int defaults_read_header(uint8_t head[DEFAULTS_HEADER])
{
    if (s_defaults == NULL ||
        esp_partition_read(s_defaults, 0, head, DEFAULTS_HEADER) != ESP_OK ||
        get_le32(head) != DEFAULTS_MAGIC || head[4] != DEFAULTS_VER || head[5] > DEFAULTS_MAX ||
        esp_rom_crc32_le(0, head, DEFAULTS_HEADER - 4) != get_le32(head + DEFAULTS_HEADER - 4)) {
        return -1;
    }
    return head[5];
}

/* 目录里第 n 条是不是给这种语言用的 (不分语言的也算) */
static bool defaults_entry_for(const uint8_t *head, int n, uint8_t lang)
{
    const uint8_t *e = head + DEFAULTS_DIR + 8 * n;
    return pos_ok(e[0], e[1]) && (e[2] == 0 || e[2] == lang + 1);
}

/* 出厂清单的状态数据, 每种语言一份 (文字宽度不一样) */
static void defaults_todo(const uint8_t *head, uint8_t lang, todo_meta_t *out)
{
    const uint8_t *p = head + DEFAULTS_TODO + lang * DEFAULTS_TODO_LEN;

    out->count = p[0] <= TODO_MAX_ITEMS ? p[0] : TODO_MAX_ITEMS;
    out->done = p[1];
    for (int i = 0; i < TODO_MAX_ITEMS; i++) {
        out->width[i] = p[2 + 2 * i] | (p[3 + 2 * i] << 8);
    }
}

/* 记下当前语言的出厂内容每一帧的 CRC。开机和换语言之后调用 */
static void defaults_scan(void)
{
    static uint8_t head[DEFAULTS_HEADER];
    int count = defaults_read_header(head);
    uint32_t valid = 0;

    for (int n = 0; n < count; n++) {
        const uint8_t *e = head + DEFAULTS_DIR + 8 * n;
        if (defaults_entry_for(head, n, s_lang)) {
            valid |= 1u << slot_of(e[0], e[1]);
            s_def_crc[slot_of(e[0], e[1])] = get_le32(e + 4);
        }
    }
    s_def_valid = valid;
}

/* 把 defaults 分区里的第 n 帧拷进它的槽。成功返回 true, crc 是拷进去的内容的 CRC */
static bool defaults_copy(const uint8_t *head, int n, uint32_t *crc_out)
{
    static uint8_t buf[4096];
    const uint8_t *e = head + DEFAULTS_DIR + 8 * n;
    uint32_t dst = slot_of(e[0], e[1]) * SLOT_SIZE;
    uint32_t src = DEFAULTS_HEADER + (uint32_t)n * EPD_FRAME_BYTES;
    uint32_t crc = 0;
    bool ok = esp_partition_erase_range(s_part, dst, SLOT_SIZE) == ESP_OK;

    for (uint32_t off = 0; ok && off < EPD_FRAME_BYTES; off += sizeof(buf)) {
        uint32_t len = EPD_FRAME_BYTES - off < sizeof(buf) ? EPD_FRAME_BYTES - off : sizeof(buf);
        ok = esp_partition_read(s_defaults, src + off, buf, len) == ESP_OK &&
             esp_partition_write(s_part, dst + off, buf, len) == ESP_OK;
        crc = esp_rom_crc32_le(crc, buf, len);
    }
    if (!ok || crc != get_le32(e + 4)) {
        ESP_LOGE(TAG, "出厂内容 模块 %d 第 %d 张 拷贝失败", e[0], e[1]);
        return false;
    }
    *crc_out = crc;
    return true;
}

/*
 * 装入出厂演示内容: 清空四个模块, 把 defaults 分区里当前语言的每一帧拷进对应的位置, 然后显示指定的开机画面。
 * 第一次开机和长按 K3 时调用。分区不存在或内容不对时什么都不动。
 */
static void do_defaults(void)
{
    static uint8_t head[DEFAULTS_HEADER];
    store_t fresh = { .magic = STORE_MAGIC, .cur_mod = MOD_NONE };
    int count = defaults_read_header(head);

    if (count < 0) {
        ESP_LOGW(TAG, "没有可用的出厂演示内容");
        set_state(ST_IDLE, ERR_NONE);
        return;
    }

    /* 先把目录清空落盘: 拷到一半断电的话, 下次开机是空的, 不会显示半截的图 */
    s_store = fresh;
    store_save();
    ble_xfer_notify_status();

    for (int n = 0; n < count; n++) {
        const uint8_t *e = head + DEFAULTS_DIR + 8 * n;
        uint32_t crc;

        if (defaults_entry_for(head, n, s_lang) && defaults_copy(head, n, &crc)) {
            fresh.valid |= 1u << slot_of(e[0], e[1]);
            fresh.crc[slot_of(e[0], e[1])] = crc;
        }
    }
    defaults_todo(head, s_lang, &fresh.todo);
    s_store = fresh;
    store_save();
    ESP_LOGI(TAG, "已装入出厂演示内容 (语言 %d), 目录位图 %06x", s_lang, (unsigned)s_store.valid);

    /* 显示清单里指定的开机画面; 它没装上就退而求其次, 找第一个有内容的 */
    uint8_t mod = head[6], idx = head[7];
    if (!has(mod, idx)) {
        mod = MOD_NONE;
        for (int m = 0; m < MOD_COUNT && mod == MOD_NONE; m++) {
            int i = next_in(m, -1);
            if (i >= 0) {
                mod = m;
                idx = i;
            }
        }
    }
    if (mod == MOD_NONE) {
        set_state(ST_ERROR, ERR_FLASH);
        return;
    }
    s_target_mod = mod;
    s_target_idx = idx;
    set_state(ST_REFRESHING, ERR_NONE);
    do_show(mod, idx, false, true);
}

/*
 * 换语言: 还是出厂内容的位置 (CRC 和旧语言的出厂内容一样), 如果新语言有另一份, 就换成新语言的那一份。
 * 用户自己发来的内容不动。屏上正好是被换掉的那一张时重刷一次。
 */
static void do_lang(uint8_t lang)
{
    static uint8_t head[DEFAULTS_HEADER];
    int count = defaults_read_header(head);
    bool redraw = false;

    for (int n = 0; n < count; n++) {
        const uint8_t *e = head + DEFAULTS_DIR + 8 * n;
        if (e[2] != lang + 1 || !pos_ok(e[0], e[1])) {
            continue;                           /* 只看新语言专用的帧; 不分语言的不用换 */
        }
        uint8_t mod = e[0], idx = e[1];
        int slot = slot_of(mod, idx);
        uint32_t crc;

        if (!has(mod, idx) || !(s_def_valid >> slot & 1) || s_store.crc[slot] != s_def_crc[slot]) {
            continue;                           /* 这个位置已经不是出厂内容 */
        }
        bool shown = s_store.cur_mod == mod && s_store.cur_idx[mod] == idx;
        s_store.valid &= ~(1u << slot);         /* 和收图一样: 先标成空并落盘, 中途断电不会留下半截的图 */
        store_save();
        if (!defaults_copy(head, n, &crc)) {
            if (shown) {
                s_store.cur_mod = MOD_NONE;
                store_save();
            }
            continue;
        }
        s_store.valid |= 1u << slot;
        s_store.crc[slot] = crc;
        if (mod == MOD_TODO) {                  /* 文字宽度跟着换; 已经勾掉的保持不变 */
            todo_meta_t meta;
            defaults_todo(head, lang, &meta);
            meta.done = s_store.todo.done & (uint8_t)((1u << meta.count) - 1);
            s_store.todo = meta;
        }
        store_save();
        redraw = redraw || shown;
    }
    s_lang = lang;
    lang_save();
    defaults_scan();
    ESP_LOGI(TAG, "出厂内容的语言改为 %d", lang);

    if (redraw) {
        s_target_mod = s_store.cur_mod;
        s_target_idx = s_store.cur_idx[s_store.cur_mod];
        set_state(ST_REFRESHING, ERR_NONE);
        do_show(s_target_mod, s_target_idx, false, true);
    } else {
        set_state(ST_IDLE, ERR_NONE);
    }
}

static void worker_task(void *arg)
{
    event_t ev;

    while (1) {
        if (xQueueReceive(s_evq, &ev, portMAX_DELAY) != pdTRUE) {
            continue;
        }
        switch (ev.type) {
        case EV_ERASE:  do_erase(ev.mod, ev.idx);               break;
        case EV_COMMIT: do_show(ev.mod, ev.idx, true, ev.show); break;
        case EV_SHOW:   do_show(ev.mod, ev.idx, false, true);   break;
        case EV_DEFAULTS: do_defaults();                        break;
        case EV_LANG:   do_lang(ev.mod);                        break;
        }
    }
}

/* ---------------- 按键 ---------------- */

static void blink_red(void)
{
    s_reject_until = now_ms() + 150;        /* 灯由 led_task 点 */
}

static bool keys_allowed(void)
{
    return !is_busy() && s_state != ST_RECEIVING;
}

/* 屏上已经是这个模块时再按它的键: 照片/壁纸 下一张; 清单 勾掉下一项, 全勾完后再按一次全部清空 */
static void key_action(void)
{
    uint8_t m = s_store.cur_mod;

    if (m == MOD_PHOTO || m == MOD_WALL) {
        int next = next_in(m, s_store.cur_idx[m]);
        if (next < 0 || next == s_store.cur_idx[m]) {
            blink_red();                /* 只有这一张 */
            return;
        }
        ESP_LOGI(TAG, "按键: 模块 %d 下一张 %d", m, next);
        request_show(m, next);
    } else if (m == MOD_TODO && has(MOD_TODO, 0) && s_store.todo.count > 0) {
        uint8_t all = (1u << s_store.todo.count) - 1;
        if ((s_store.todo.done & all) == all) {
            s_store.todo.done = 0;
        } else {
            for (int i = 0; i < s_store.todo.count; i++) {
                if (!(s_store.todo.done & (1 << i))) {
                    s_store.todo.done |= 1 << i;
                    break;
                }
            }
        }
        store_save();
        ESP_LOGI(TAG, "按键: 清单完成位图 %02x", s_store.todo.done);
        request_show(MOD_TODO, 0);
    } else {
        blink_red();                    /* 工牌只有一张, 没有可做的 */
    }
}

/* K1 K2 K3: 切到这个键对应的模块; 已经在这个模块就做它的动作 */
static void key_module(int key)
{
    uint8_t m = s_keymap[key];

    if (m == MOD_CLOCK) {
        if (!s_time_set || s_store.cur_mod == MOD_CLOCK) {
            blink_red();                /* 还没对过时; 或者已经是时钟, 它自己每分钟会刷 */
        } else {
            ESP_LOGI(TAG, "K%d: 切到时钟", key + 1);
            request_show(MOD_CLOCK, 0);
        }
        return;
    }
    if (s_store.cur_mod == m && has(m, s_store.cur_idx[m])) {
        key_action();
        return;
    }
    int idx = has(m, s_store.cur_idx[m]) ? s_store.cur_idx[m] : next_in(m, -1);
    if (idx < 0) {
        blink_red();                    /* 这个模块里还没有内容 */
        return;
    }
    ESP_LOGI(TAG, "K%d: 切到模块 %d 第 %d 张", key + 1, m, idx);
    request_show(m, idx);
}

/* 开始装入出厂演示内容 (调用前已确认不忙)。期间和擦除一样算"忙", 亮白灯 */
static void request_defaults(void)
{
    s_received = 0;
    set_state(ST_PREPARING, ERR_NONE);
    post(EV_DEFAULTS, 0, 0, 0);
}

static void key_task(void *arg)
{
    const gpio_num_t pins[KEY_COUNT] = { PIN_KEY_1, PIN_KEY_2, PIN_KEY_3 };
    uint16_t low[KEY_COUNT] = {0};              /* 每个键已经连续按住多少个 20 ms */
    const int warn = RESTORE_WARN_MS / 20, hold = RESTORE_HOLD_MS / 20;
    const int long_key = KEY_COUNT - 1;         /* K3 兼作长按恢复出厂 */

    for (int i = 0; i < KEY_COUNT; i++) {
        gpio_reset_pin(pins[i]);
        gpio_set_direction(pins[i], GPIO_MODE_INPUT);
        gpio_set_pull_mode(pins[i], GPIO_PULLUP_ONLY);
    }
    vTaskDelay(pdMS_TO_TICKS(200));             /* 等上拉稳定 */
    while (1) {
        for (int i = 0; i < KEY_COUNT; i++) {
            bool down = gpio_get_level(pins[i]) == 0;
            uint16_t held = low[i];

            low[i] = !down ? 0 : (held < 0xFFFF ? held + 1 : held);
            if (i == long_key && !down) {
                s_restore_warn = false;
            }
            if (!keys_allowed()) {
                continue;
            }
            if (i == long_key) {
                /* K3 要区分短按和长按, 所以短按在松手时才算 */
                if (down && low[i] == warn) {
                    s_restore_warn = true;              /* 红灯: 再按住就恢复出厂内容, 现在松手则什么都不做 */
                } else if (down && low[i] == hold) {
                    ESP_LOGW(TAG, "K3 长按: 恢复出厂演示内容");
                    s_restore_warn = false;
                    request_defaults();
                } else if (!down && held >= 3 && held < warn) {
                    key_module(i);
                }                                       /* 按了 1~5 秒就松手: 取消, 什么都不做 */
            } else if (down && low[i] == 3) {           /* 连续 60 ms 为低才算按下, 按住不重复 */
                key_module(i);
            }
        }
        /* 手机要求换语言: 等不忙了再换 (状态先变成"准备中", 所以只会发起一次) */
        if (s_lang_want != s_lang && keys_allowed()) {
            s_received = 0;
            set_state(ST_PREPARING, ERR_NONE);
            post(EV_LANG, s_lang_want, 0, 0);
        }
        /* 时钟模式: 每分钟刷一次。在上一分钟的第 30 秒开始刷, 刷完正好到整分 */
        if (s_store.cur_mod == MOD_CLOCK && s_time_set && keys_allowed() &&
            now_ms() - s_last_cmd_ms > 5000 && clock_target_minute() != s_clock_shown) {
            request_show(MOD_CLOCK, 0);
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

void app_main(void)
{
    epd_gpio_init();

    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    s_part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x40, "image");
    if (s_part == NULL || s_part->size < SLOT_COUNT * SLOT_SIZE) {
        ESP_LOGE(TAG, "找不到 image 分区或太小, 检查分区表");
        epd_led(true, false, false);
        return;
    }
    s_defaults = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, 0x41, "defaults");
    lang_load();
    defaults_scan();
    keymap_load();
    bool first_boot = !store_load();
    device_info_init();

    s_evq = xQueueCreate(4, sizeof(event_t));
    xTaskCreate(worker_task, "worker", 4096, NULL, 5, NULL);
    xTaskCreate(key_task, "keys", 3072, NULL, 4, NULL);
    xTaskCreate(led_task, "led", 2048, NULL, 3, NULL);
    ble_xfer_init();

    static char info[512];                      /* 蓝牙起来之后再取, 这样里面的蓝牙地址是最终在用的 */
    device_info_text(info, sizeof(info));
    ESP_LOGI(TAG, "设备信息:\n%s", info);
    if (first_boot) {
        ESP_LOGI(TAG, "第一次开机, 装入出厂演示内容");
        request_defaults();
    }
    ESP_LOGI(TAG, "就绪, 等待 BLE 连接或按键");
}
