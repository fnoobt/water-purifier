/**
 * @file filter_manager.c
 * @brief 五级滤芯管理与用水量统计模块实现
 * @note 管理滤芯寿命、总用水量、制水速率
 */

#include "filter_manager.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <string.h>
#include <math.h>
#include <time.h>

static const char *TAG = "FILTER_MGR";

// ==================== NVS命名空间 ====================

#define NVS_FILTERS_NAMESPACE "wp_filters"

// ==================== 累加器精度单位 ====================
// 使用整数累加器，单位为毫升(mL)，避免浮点精度误差累积
#define ACCUMULATOR_UNIT_ML    1      // 1mL精度
#define ACCUMULATOR_COMMIT_THRESHOLD 1000  // >=1000mL(1L)时提交

// ==================== 私有变量 ====================

// 滤芯默认时间寿命（小时）
static const uint32_t filter_default_time_hours[FILTER_COUNT] = {
    2190,   // PP棉：3个月
    4380,   // 颗粒活性炭：6个月
    4380,   // 压缩活性炭：6个月
    17520,  // RO膜：24个月
    6570,   // 后置活性炭：9个月
};

// 滤芯名称
static const char* const filter_names[FILTER_COUNT] = {
    "PP棉",
    "颗粒活性炭",
    "压缩活性炭",
    "RO膜",
    "后置活性炭"
};

// 滤芯默认容量（升）
static const uint32_t filter_default_capacities[FILTER_COUNT] = {
    FILTER_DEFAULT_LIFE_PP,
    FILTER_DEFAULT_LIFE_GRANULAR,
    FILTER_DEFAULT_LIFE_COMPRESSED,
    FILTER_DEFAULT_LIFE_RO,
    FILTER_DEFAULT_LIFE_POST
};

static struct {
    bool initialized;

    // 并发保护互斥锁
    SemaphoreHandle_t mutex;

    // 五级滤芯管理
    filter_info_t filters[FILTER_COUNT];
    uint32_t total_water_used;

    // 用水量累积器（整数，单位mL，避免浮点精度误差）
    // 每级滤芯独立累加器，重置时仅清除对应滤芯的累加器
    uint32_t filter_accumulator_ml[FILTER_COUNT];  // 每级滤芯独立累加器(mL)

    // 全局总量余量：每个流量增量只累计一次，避免在五级循环中重复加总
    // total_water_used/total_production_water 为整升历史基线，余量单独持久化
    uint32_t total_pre_ml;   // 前三级总过水量余量(mL)
    uint32_t total_post_ml;  // 后两级总制水量余量(mL)

    // RO制水速率（升/小时）
    float production_rate_lph;

    // 废水流量（升/小时），用于计算制水状态前三级实际过水量
    float waste_flow_lph;

    // 增压泵流量（升/小时），用于计算冲洗状态前三级实际过水量
    float pump_flow_lph;

    // 总制水量（仅PRODUCTION状态产出的纯水，用于RO膜/后置炭寿命计算和显示）
    uint32_t total_production_water;

    // NVS写入控制（按周期检查，不每次写入）
    bool save_needed;

    // NVS保存失败计数（用于告警）
    uint8_t save_fail_count;
} fctx = {
    .initialized = false,
    .mutex = NULL,
    .total_water_used = 0,
    .total_production_water = 0,
    .filter_accumulator_ml = {0, 0, 0, 0, 0},  // 五级滤芯独立累加器初始化为0
    .total_pre_ml = 0,
    .total_post_ml = 0,
    .production_rate_lph = 12.0f,  // 默认汇通75G
    .waste_flow_lph = 18.0f,       // 默认300CC (300*60/1000)
    .pump_flow_lph = 33.0f,        // 默认三角洲50G增压泵 (0.55L/min × 60)
    .save_needed = false,
    .save_fail_count = 0,
};

// ==================== 私有函数 ====================

static void load_from_nvs(void);
static esp_err_t save_to_nvs_locked(void);  // 假定已持有锁
static void fixup_filter_time_on_ntp_sync_locked(void);  // 假定已持有锁
static void update_filter_time_percentage_locked(void);  // 假定已持有锁
static void recalc_water_percentages_locked(void);  // 重新计算各滤芯水量百分比（前三级用总用水量，后两级用总制水量）
static bool commit_accumulators_locked(void);  // 提交累加器水量，返回是否实际提交

// ==================== 辅助宏 ====================

// 获取锁，超时返回ESP_ERR_TIMEOUT（用于返回esp_err_t的函数）
#define LOCK_GET(timeout_ms) \
    do { \
        if (!fctx.mutex) return ESP_ERR_INVALID_STATE; \
        if (xSemaphoreTake(fctx.mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) { \
            ESP_LOGW(TAG, "mutex获取超时"); \
            return ESP_ERR_TIMEOUT; \
        } \
    } while(0)

// 获取锁，超时直接返回（用于void函数）
#define LOCK_GET_VOID(timeout_ms) \
    do { \
        if (!fctx.mutex) { ESP_LOGW(TAG, "mutex未初始化"); return; } \
        if (xSemaphoreTake(fctx.mutex, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) { \
            ESP_LOGW(TAG, "mutex获取超时"); return; \
        } \
    } while(0)

// 释放锁
#define LOCK_GIVE() \
    do { \
        if (fctx.mutex) xSemaphoreGive(fctx.mutex); \
    } while(0)

// ==================== NVS加载 ====================

static void load_from_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_FILTERS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        ESP_LOGI(TAG, "NVS中无滤芯数据，使用默认值");
        return;
    }

    // 加载总用水量
    nvs_get_u32(handle, "total_water", &fctx.total_water_used);

    // 加载总制水量（新增字段，不存在时使用默认值0）
    nvs_get_u32(handle, "total_prod", &fctx.total_production_water);

    // 加载全局总量余量（新字段，旧固件不存在时从0开始，不从滤芯余量反推）
    if (nvs_get_u32(handle, "tpre_ml", &fctx.total_pre_ml) != ESP_OK) {
        fctx.total_pre_ml = 0;
    }
    if (nvs_get_u32(handle, "tpost_ml", &fctx.total_post_ml) != ESP_OK) {
        fctx.total_post_ml = 0;
    }

    // 加载累加器（新格式：每级滤芯独立）
    bool has_new_acc = false;
    for (int i = 0; i < FILTER_COUNT; i++) {
        char key[16];
        snprintf(key, sizeof(key), "acc_%d", i);
        if (nvs_get_u32(handle, key, &fctx.filter_accumulator_ml[i]) == ESP_OK) {
            has_new_acc = true;
        } else {
            fctx.filter_accumulator_ml[i] = 0;
        }
    }

    // 兼容旧格式：如果新字段不存在，加载旧格式并迁移
    if (!has_new_acc) {
        uint32_t old_pre_acc = 0, old_post_acc = 0;
        bool has_old_pre = (nvs_get_u32(handle, "pre_acc", &old_pre_acc) == ESP_OK);
        bool has_old_post = (nvs_get_u32(handle, "post_acc", &old_post_acc) == ESP_OK);

        if (has_old_pre || has_old_post) {
            ESP_LOGI(TAG, "迁移旧累加器格式: pre=%lu, post=%lu", old_pre_acc, old_post_acc);
            // 前三级共享旧pre_acc（串联关系，处理相同水量）
            for (int i = 0; i <= 2; i++) {
                fctx.filter_accumulator_ml[i] = old_pre_acc;
            }
            // 后两级共享旧post_acc
            for (int i = 3; i <= 4; i++) {
                fctx.filter_accumulator_ml[i] = old_post_acc;
            }
            // 清除旧字段：关闭只读handle，重新以读写模式打开
            nvs_close(handle);
            nvs_handle_t rw_handle;
            if (nvs_open(NVS_FILTERS_NAMESPACE, NVS_READWRITE, &rw_handle) == ESP_OK) {
                nvs_erase_key(rw_handle, "pre_acc");
                nvs_erase_key(rw_handle, "post_acc");
                esp_err_t ce = nvs_commit(rw_handle);
                nvs_close(rw_handle);
                if (ce == ESP_OK) {
                    ESP_LOGD(TAG, "旧累加器key已清除");
                }
            }
            // 重新以只读模式打开，继续加载剩余字段
            if (nvs_open(NVS_FILTERS_NAMESPACE, NVS_READONLY, &handle) != ESP_OK) {
                return;  // 无法重新打开，退出
            }
        }
    }

    // 加载制水速率
    int32_t rate_i32;
    if (nvs_get_i32(handle, "prod_rate", &rate_i32) == ESP_OK) {
        fctx.production_rate_lph = rate_i32 / 100.0f;
    }

    // 加载各级滤芯数据
    for (int i = 0; i < FILTER_COUNT; i++) {
        char key[16];

        // 已用水量
        snprintf(key, sizeof(key), "f%d_used", i);
        nvs_get_u32(handle, key, &fctx.filters[i].used_liters);

        // 重置时间（NTP未同步时使用0，等待fixup修正）
        snprintf(key, sizeof(key), "f%d_reset", i);
        uint32_t reset_time = 0;  // 默认0，表示未同步
        if (nvs_get_u32(handle, key, &reset_time) == ESP_OK) {
            // 验证时间戳有效性（> 2020-01-01）
            if (reset_time > 1577836800UL) {
                fctx.filters[i].last_reset_time = reset_time;
            } else {
                // 无效时间戳，标记为0等待fixup
                fctx.filters[i].last_reset_time = 0;
            }
        }

        // 自定义容量
        snprintf(key, sizeof(key), "f%d_cap", i);
        uint32_t cap;
        if (nvs_get_u32(handle, key, &cap) == ESP_OK) {
            fctx.filters[i].total_liters = cap;
        }

        // 时间寿命
        snprintf(key, sizeof(key), "f%d_time", i);
        uint32_t t;
        if (nvs_get_u32(handle, key, &t) == ESP_OK) {
            fctx.filters[i].time_limit_hours = t;
        }

        // 水量百分比基线（重置时的累计总量，向后兼容：不存在则默认0）
        snprintf(key, sizeof(key), "f%d_base", i);
        uint32_t b;
        if (nvs_get_u32(handle, key, &b) == ESP_OK) {
            fctx.filters[i].water_used_at_reset = b;
        }
        // else: water_used_at_reset 已随结构体初始化为 0

    }

    // 统一重新计算水量百分比（前三级用总用水量减基线，后两级用总制水量减基线）
    recalc_water_percentages_locked();

    nvs_close(handle);
    ESP_LOGI(TAG, "滤芯数据已加载: 总用水%luL(+%lumL), 总制水%luL(+%lumL), 累加器[%lu,%lu,%lu,%lu,%lu]mL",
             fctx.total_water_used, fctx.total_pre_ml,
             fctx.total_production_water, fctx.total_post_ml,
             fctx.filter_accumulator_ml[0], fctx.filter_accumulator_ml[1], fctx.filter_accumulator_ml[2],
             fctx.filter_accumulator_ml[3], fctx.filter_accumulator_ml[4]);
}

// 内部保存函数（假定已持有锁）
static esp_err_t save_to_nvs_locked(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_FILTERS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "NVS打开失败: %s", esp_err_to_name(err));
        return err;
    }

    // 标准NVS为写穿模式：nvs_set_* 立即写入flash，nvs_commit 是空操作恒返回OK。
    // 必须逐项检查set返回值，否则NVS写满时数据静默丢失且save_needed被误清。
    // 单个set失败不中断后续键（尽力而为），任一失败即视为整体保存失败。
    esp_err_t set_err = ESP_OK;
#define NVS_SET_CHK(call) do { \
    esp_err_t e_ = (call); \
    if (e_ != ESP_OK && set_err == ESP_OK) set_err = e_; \
} while (0)

    NVS_SET_CHK(nvs_set_u32(handle, "total_water", fctx.total_water_used));
    NVS_SET_CHK(nvs_set_u32(handle, "total_prod", fctx.total_production_water));  // 保存总制水量
    NVS_SET_CHK(nvs_set_u32(handle, "tpre_ml", fctx.total_pre_ml));
    NVS_SET_CHK(nvs_set_u32(handle, "tpost_ml", fctx.total_post_ml));

    // 保存独立累加器（新格式）
    for (int i = 0; i < FILTER_COUNT; i++) {
        char key[16];
        snprintf(key, sizeof(key), "acc_%d", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filter_accumulator_ml[i]));
    }

    NVS_SET_CHK(nvs_set_i32(handle, "prod_rate", (int32_t)(fctx.production_rate_lph * 100)));

    for (int i = 0; i < FILTER_COUNT; i++) {
        char key[16];

        snprintf(key, sizeof(key), "f%d_used", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filters[i].used_liters));

        snprintf(key, sizeof(key), "f%d_reset", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filters[i].last_reset_time));

        snprintf(key, sizeof(key), "f%d_cap", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filters[i].total_liters));

        snprintf(key, sizeof(key), "f%d_time", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filters[i].time_limit_hours));

        snprintf(key, sizeof(key), "f%d_base", i);
        NVS_SET_CHK(nvs_set_u32(handle, key, fctx.filters[i].water_used_at_reset));
    }
#undef NVS_SET_CHK

    err = nvs_commit(handle);
    nvs_close(handle);
    if (set_err != ESP_OK) {
        err = set_err;  // set失败视为保存失败：保留save_needed，触发重试与告警
    }

    if (err == ESP_OK) {
        fctx.save_needed = false;
        fctx.save_fail_count = 0;
        ESP_LOGD(TAG, "滤芯数据已保存");
    } else {
        ESP_LOGW(TAG, "NVS提交失败: %s", esp_err_to_name(err));
        fctx.save_fail_count++;
        if (fctx.save_fail_count >= 3) {
            ESP_LOGE(TAG, "NVS连续保存失败%d次，滤芯数据可能丢失！", fctx.save_fail_count);
        }
    }
    return err;
}

// ==================== 辅助函数（假定已持有锁） ====================

// 2020-01-01：早于该时间认为墙钟未同步（与load_from_nvs的校验一致）
#define FILTER_WALL_CLOCK_VALID_EPOCH  1577836800UL

static bool filter_wall_clock_valid(time_t now_sec)
{
    return (uint64_t)now_sec > (uint64_t)FILTER_WALL_CLOCK_VALID_EPOCH;
}

/**
 * @brief 在NTP同步后回补滤芯重置时间戳
 * @note 假定已持有锁，初始化时last_reset_time=0表示未同步
 */
static void fixup_filter_time_on_ntp_sync_locked(void)
{
    time_t now_sec = time(NULL);
    if (!filter_wall_clock_valid(now_sec)) return;  // NTP仍未同步

    bool fixed = false;
    for (int i = 0; i < FILTER_COUNT; i++) {
        // 时间戳<=1表示未同步，需要修正（0或1都是无效值）
        if (fctx.filters[i].last_reset_time <= 1) {
            fctx.filters[i].last_reset_time = (uint32_t)now_sec;
            fixed = true;
        }
    }
    if (fixed) {
        ESP_LOGI(TAG, "NTP已同步，修正滤芯日历时间戳为%lu", (uint32_t)now_sec);
        // 立即保存修正后的时间戳
        fctx.save_needed = true;
        save_to_nvs_locked();
    }
}

/**
 * @brief 重新计算所有滤芯的水量百分比
 * @note 前三级使用 total_water_used（总用水量，串联处理相同进水）
 *       后两级使用 total_production_water（总制水量，仅计算纯水产出）
 *       各滤芯减去自身的 water_used_at_reset 基线，保证重置后百分比从100%开始
 *       假定已持有锁
 */
static void recalc_water_percentages_locked(void)
{
    for (int i = 0; i < FILTER_COUNT; i++) {
        if (fctx.filters[i].total_liters > 0) {
            // 前三级用总用水量，后两级用总制水量，减去重置时的基线
            uint32_t total = (i <= 2) ? fctx.total_water_used : fctx.total_production_water;
            uint32_t baseline = fctx.filters[i].water_used_at_reset;
            uint32_t used = (total > baseline) ? (total - baseline) : 0;
            float remaining = 1.0f - (float)used / fctx.filters[i].total_liters;
            if (remaining < 0) remaining = 0;
            if (remaining > 1) remaining = 1;
            fctx.filters[i].percentage = (uint8_t)(remaining * 100);
        }
    }
}

/**
 * @brief 更新所有滤芯的时间维度寿命百分比
 * @note 假定已持有锁
 */
static void update_filter_time_percentage_locked(void)
{
    // 先重新计算水量百分比（前三级用总用水量，后两级用总制水量）
    recalc_water_percentages_locked();

    time_t now_sec = time(NULL);
    uint64_t boot_elapsed_sec = 0;

    // 与fixup函数保持一致，使用2020-01-01阈值判断墙钟是否有效
    if (!filter_wall_clock_valid(now_sec)) {
        boot_elapsed_sec = (uint64_t)(esp_timer_get_time() / 1000000ULL);
        ESP_LOGD(TAG, "NTP未同步，使用启动时间估算滤芯日历寿命");
    }

    for (int i = 0; i < FILTER_COUNT; i++) {
        uint32_t elapsed_hours = 0;

        // 时间戳>1表示已同步，才能计算日历寿命
        if (fctx.filters[i].time_limit_hours > 0 && fctx.filters[i].last_reset_time > 1) {
            if (now_sec > 1 && now_sec >= (time_t)fctx.filters[i].last_reset_time) {
                elapsed_hours = (uint32_t)((now_sec - fctx.filters[i].last_reset_time) / 3600);
            } else if (boot_elapsed_sec > 0) {
                // NTP未同步时，使用启动时间估算（上限为启动时间）
                elapsed_hours = (uint32_t)(boot_elapsed_sec / 3600);
            }

            if (elapsed_hours > 0 && elapsed_hours < fctx.filters[i].time_limit_hours) {
                float time_remaining = 1.0f - (float)elapsed_hours / fctx.filters[i].time_limit_hours;
                if (time_remaining < 0) time_remaining = 0;
                if (time_remaining > 1) time_remaining = 1;
                fctx.filters[i].time_percentage = (uint8_t)(time_remaining * 100);
            } else if (elapsed_hours >= fctx.filters[i].time_limit_hours) {
                fctx.filters[i].time_percentage = 0;
            }
        } else if (fctx.filters[i].last_reset_time <= 1) {
            // 时间戳无效，保持time_percentage=100（初始化时已设为100）
            // 等待fixup修正后才能计算日历寿命
        }

        // 有效寿命 = min(水量%, 时间%)
        fctx.filters[i].effective_percentage =
            (fctx.filters[i].percentage < fctx.filters[i].time_percentage) ?
            fctx.filters[i].percentage : fctx.filters[i].time_percentage;

        // 检查是否需要更换（低于10%）
        bool needs_replacement = (fctx.filters[i].effective_percentage < 10);

        if (needs_replacement && !fctx.filters[i].replacement_needed) {
            ESP_LOGW(TAG, "%s滤芯寿命不足10%%，请及时更换", filter_names[i]);
        }

        fctx.filters[i].replacement_needed = needs_replacement;
    }
}

/**
 * @brief 提交累加器中的整升水量
 * @note 假定已持有锁。每级滤芯只更新自己的used_liters；两个全局总量分别只由
 *       total_pre_ml/total_post_ml 进位一次，绝不在五级循环内重复累加。
 * @return true 本次有实际水量提交（>=1L）
 */
static bool commit_accumulators_locked(void)
{
    bool did_commit = false;

    // 1. 每级滤芯提交自己的独立累加器
    for (int i = 0; i < FILTER_COUNT; i++) {
        if (fctx.filter_accumulator_ml[i] >= ACCUMULATOR_COMMIT_THRESHOLD) {
            did_commit = true;
            uint32_t liters = fctx.filter_accumulator_ml[i] / 1000;
            fctx.filter_accumulator_ml[i] %= 1000;

            if (UINT32_MAX - fctx.filters[i].used_liters >= liters) {
                fctx.filters[i].used_liters += liters;
            } else {
                ESP_LOGW(TAG, "滤芯%d已用水量溢出，设置为最大值", i + 1);
                fctx.filters[i].used_liters = UINT32_MAX;
            }
        }
    }

    // 2. 前三级总过水量：每个pre输入只累计一次
    uint32_t pre_liters = fctx.total_pre_ml / 1000;
    if (pre_liters > 0) {
        did_commit = true;
        fctx.total_pre_ml %= 1000;
        if (UINT32_MAX - fctx.total_water_used >= pre_liters) {
            fctx.total_water_used += pre_liters;
        } else {
            ESP_LOGW(TAG, "总用水量溢出，设置为最大值");
            fctx.total_water_used = UINT32_MAX;
        }
    }

    // 3. 后两级总制水量：每个post输入只累计一次
    uint32_t post_liters = fctx.total_post_ml / 1000;
    if (post_liters > 0) {
        did_commit = true;
        fctx.total_post_ml %= 1000;
        if (UINT32_MAX - fctx.total_production_water >= post_liters) {
            fctx.total_production_water += post_liters;
        } else {
            ESP_LOGW(TAG, "总制水量溢出，设置为最大值");
            fctx.total_production_water = UINT32_MAX;
        }
    }

    return did_commit;
}

/**
 * @brief 强制提交指定滤芯的全部累加器水量（包括<1L余数）
 * @note 用于重置滤芯前，确保该级已用水量不丢失。余数向上舍入到1L。
 *       只更新该滤芯used_liters，不修改两个全局总量及其余量。
 * @param filter_idx 滤芯索引
 */
static void force_commit_accumulator_locked(int filter_idx)
{
    uint32_t ml = fctx.filter_accumulator_ml[filter_idx];
    if (ml == 0) return;

    uint32_t liters = ml / 1000;
    uint32_t remainder = ml % 1000;
    uint32_t total_liters = liters + (remainder > 0 ? 1 : 0);

    if (UINT32_MAX - fctx.filters[filter_idx].used_liters >= total_liters) {
        fctx.filters[filter_idx].used_liters += total_liters;
    } else {
        fctx.filters[filter_idx].used_liters = UINT32_MAX;
        ESP_LOGW(TAG, "滤芯%d已用水量溢出，设置为最大值", filter_idx + 1);
    }

    fctx.filter_accumulator_ml[filter_idx] = 0;
    fctx.save_needed = true;

    ESP_LOGD(TAG, "滤芯%d强制提交 %luml → %luL（余数进位）",
             filter_idx + 1, (unsigned long)ml, (unsigned long)total_liters);
}

// ==================== 初始化 ====================

esp_err_t filter_mgr_init(void)
{
    if (fctx.initialized) {
        return ESP_OK;
    }

    // 创建互斥锁
    fctx.mutex = xSemaphoreCreateMutex();
    if (!fctx.mutex) {
        ESP_LOGE(TAG, "创建互斥锁失败");
        return ESP_ERR_NO_MEM;
    }

    // 获取锁，保护后续初始化操作
    if (xSemaphoreTake(fctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "初始化时获取互斥锁超时");
        vSemaphoreDelete(fctx.mutex);
        fctx.mutex = NULL;
        return ESP_ERR_TIMEOUT;
    }

    // 初始化滤芯默认状态（NTP未同步时时间戳为0）
    time_t now_sec = time(NULL);
    uint32_t init_time = (now_sec > 1) ? (uint32_t)now_sec : 0;  // NTP同步时用真实时间，否则用0

    for (int i = 0; i < FILTER_COUNT; i++) {
        fctx.filters[i].percentage = 100;
        fctx.filters[i].time_percentage = 100;
        fctx.filters[i].effective_percentage = 100;
        fctx.filters[i].used_liters = 0;
        fctx.filters[i].total_liters = filter_default_capacities[i];
        fctx.filters[i].time_limit_hours = filter_default_time_hours[i];
        fctx.filters[i].last_reset_time = init_time;  // 0表示未同步，等待fixup修正
        fctx.filters[i].replacement_needed = false;
        strncpy(fctx.filters[i].name, filter_names[i], sizeof(fctx.filters[i].name) - 1);
    }

    // 从NVS恢复滤芯状态
    load_from_nvs();

    // 初始化完成后，重新计算有效寿命
    // 注意：此时可能NTP未同步，时间戳为0，等待后续fixup修正
    update_filter_time_percentage_locked();

    fctx.initialized = true;

    // 如果NTP已同步，修正时间戳（需在initialized=true之后，其他任务可能已开始调用）
    time_t now_after = time(NULL);
    if (filter_wall_clock_valid(now_after)) {
        fixup_filter_time_on_ntp_sync_locked();
    }

    LOCK_GIVE();

    return ESP_OK;
}

esp_err_t filter_mgr_deinit(void)
{
    if (!fctx.initialized) {
        return ESP_OK;
    }

    // 保存未写入的数据（含不足1L余量，保持mL精度，不强制进位）
    if (fctx.save_needed) {
        LOCK_GET(100);
        save_to_nvs_locked();
        LOCK_GIVE();
    }

    // 删除互斥锁
    if (fctx.mutex) {
        vSemaphoreDelete(fctx.mutex);
        fctx.mutex = NULL;
    }

    fctx.initialized = false;
    return ESP_OK;
}

// ==================== 用水量统计 ====================

esp_err_t filter_mgr_update_water_usage(float liters)
{
    return filter_mgr_update_water_usage_dual(liters, liters);
}

esp_err_t filter_mgr_update_water_usage_dual(float pre_liters, float post_liters)
{
    // 参数校验（排除NaN、无穷大和负数，负数转换为uint32_t会导致整数下溢）
    if (!isfinite(pre_liters) || pre_liters < 0.0f) pre_liters = 0.0f;
    if (!isfinite(post_liters) || post_liters < 0.0f) post_liters = 0.0f;
    if (pre_liters <= 0.0f && post_liters <= 0.0f) {
        return ESP_OK;
    }

    LOCK_GET(100);

    // 如果NTP刚同步，回补滤芯时间戳
    fixup_filter_time_on_ntp_sync_locked();

    // 转换为毫升累加（整数累加避免浮点精度误差）
    // 安全上限：100,000L=100,000,000mL，远超单次统计周期最大水量
    // （最大流量~183L/h × 最长保存间隔24h = 4392L），防止浮点异常值导致uint32溢出
    #define MAX_SINGLE_UPDATE_LITERS  100000.0f
    if (pre_liters > MAX_SINGLE_UPDATE_LITERS) pre_liters = MAX_SINGLE_UPDATE_LITERS;
    if (post_liters > MAX_SINGLE_UPDATE_LITERS) post_liters = MAX_SINGLE_UPDATE_LITERS;
    uint32_t pre_ml = (uint32_t)(pre_liters * 1000.0f);  // 升转毫升
    uint32_t post_ml = (uint32_t)(post_liters * 1000.0f);

    // 前三级各自累加（串联关系，每级都处理相同水量）；全局余量只加一次
    if (pre_ml > 0) {
        for (int i = 0; i <= 2; i++) {
            if (UINT32_MAX - fctx.filter_accumulator_ml[i] >= pre_ml) {
                fctx.filter_accumulator_ml[i] += pre_ml;
            } else {
                fctx.filter_accumulator_ml[i] = UINT32_MAX;  // 防止溢出
            }
        }
        if (UINT32_MAX - fctx.total_pre_ml >= pre_ml) {
            fctx.total_pre_ml += pre_ml;
        } else {
            fctx.total_pre_ml = UINT32_MAX;
        }
    }
    // 后两级各自累加（串联关系，每级都处理相同水量）；全局余量只加一次
    if (post_ml > 0) {
        for (int i = 3; i <= 4; i++) {
            if (UINT32_MAX - fctx.filter_accumulator_ml[i] >= post_ml) {
                fctx.filter_accumulator_ml[i] += post_ml;
            } else {
                fctx.filter_accumulator_ml[i] = UINT32_MAX;
            }
        }
        if (UINT32_MAX - fctx.total_post_ml >= post_ml) {
            fctx.total_post_ml += post_ml;
        } else {
            fctx.total_post_ml = UINT32_MAX;
        }
    }

    // 提交整升部分
    (void)commit_accumulators_locked();

    // 更新时间维度寿命
    update_filter_time_percentage_locked();

    // 任意有效mL输入都标脏：不足1L的余量也必须随周期保存/计划重启保存持久化
    if (pre_ml > 0 || post_ml > 0) {
        fctx.save_needed = true;
    }

    LOCK_GIVE();
    return ESP_OK;
}

esp_err_t filter_mgr_set_waste_flow_lph(float lph)
{
    if (!isfinite(lph) || lph < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK_GET(50);
    fctx.waste_flow_lph = lph;
    // 注意：waste_flow_lph不被持久化（由FSM从config_manager重新计算），
    // 因此不设置save_needed，避免多余NVS写入
    LOCK_GIVE();
    return ESP_OK;
}

float filter_mgr_get_waste_flow_lph(void)
{
    float lph;
    LOCK_GET(50);
    lph = fctx.waste_flow_lph;
    LOCK_GIVE();
    return lph;
}

esp_err_t filter_mgr_set_pump_flow_lph(float lph)
{
    if (!isfinite(lph) || lph < 0) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK_GET(50);
    fctx.pump_flow_lph = lph;
    // 注意：pump_flow_lph不被持久化（由FSM从config_manager重新计算），不设置save_needed
    LOCK_GIVE();
    return ESP_OK;
}

float filter_mgr_get_pump_flow_lph(void)
{
    float lph;
    LOCK_GET(50);
    lph = fctx.pump_flow_lph;
    LOCK_GIVE();
    return lph;
}

uint32_t filter_mgr_get_total_water_usage(void)
{
    uint32_t usage;
    LOCK_GET(50);
    usage = fctx.total_water_used;
    LOCK_GIVE();
    return usage;
}

void filter_mgr_set_total_water_usage(uint32_t liters)
{
    LOCK_GET_VOID(50);
    fctx.total_water_used = liters;
    fctx.save_needed = true;
    LOCK_GIVE();
}

uint32_t filter_mgr_get_total_production_water(void)
{
    uint32_t water;
    LOCK_GET(50);
    water = fctx.total_production_water;
    LOCK_GIVE();
    return water;
}

void filter_mgr_set_total_production_water(uint32_t liters)
{
    LOCK_GET_VOID(50);
    fctx.total_production_water = liters;
    fctx.save_needed = true;
    LOCK_GIVE();
}

esp_err_t filter_mgr_get_filters_status(filters_status_t *status)
{
    if (!status) {
        return ESP_ERR_INVALID_ARG;
    }

    LOCK_GET(100);

    fixup_filter_time_on_ntp_sync_locked();
    update_filter_time_percentage_locked();

    memcpy(status->filters, fctx.filters, sizeof(fctx.filters));
    status->total_water_used = fctx.total_water_used;
    status->any_filter_needs_replacement = filter_mgr_any_filter_needs_replacement();

    LOCK_GIVE();
    return ESP_OK;
}

esp_err_t filter_mgr_reset_filter(filter_type_t filter_type)
{
    if (filter_type >= FILTER_COUNT) {
        return ESP_ERR_INVALID_ARG;
    }

    LOCK_GET(100);

    // 强制提交该滤芯的全部累加器水量（包括<1L余数，向上舍入）
    // 确保重置前不丢失水量
    force_commit_accumulator_locked(filter_type);

    // 提交其他滤芯的正常水量（>=1L）
    (void)commit_accumulators_locked();

    // 重置指定滤芯
    time_t now_sec = time(NULL);
    uint32_t reset_time = filter_wall_clock_valid(now_sec) ? (uint32_t)now_sec : 0;

    // 设置基线：记录重置时的累计总量，使 effective_used = 0 → percentage = 100%
    // 前三级用 total_water_used，后两级用 total_production_water
    fctx.filters[filter_type].water_used_at_reset =
        (filter_type <= 2) ? fctx.total_water_used : fctx.total_production_water;
    fctx.filters[filter_type].time_percentage = 100;
    fctx.filters[filter_type].effective_percentage = 100;
    fctx.filters[filter_type].used_liters = 0;
    fctx.filters[filter_type].last_reset_time = reset_time;  // 更新为本次重置时间
    fctx.filters[filter_type].replacement_needed = false;

    // 统一计算水量百分比（percentage 由 recalc 基于基线计算，= 100%）
    recalc_water_percentages_locked();

    fctx.save_needed = true;

    // 立即保存
    esp_err_t ret = save_to_nvs_locked();

    LOCK_GIVE();

    ESP_LOGI(TAG, "%s滤芯已重置", filter_names[filter_type]);
    return ret;
}

esp_err_t filter_mgr_reset_all_filters(void)
{
    LOCK_GET(100);

    // 先提交各级滤芯自身的余数（只更新该级used_liters，不修改全局总量）
    for (int i = 0; i < FILTER_COUNT; i++) {
        force_commit_accumulator_locked(i);
    }

    time_t now_sec = time(NULL);
    uint32_t reset_time = filter_wall_clock_valid(now_sec) ? (uint32_t)now_sec : 0;

    for (int i = 0; i < FILTER_COUNT; i++) {
        // 设置基线：记录重置时的累计总量，使 effective_used = 0 → percentage = 100%
        fctx.filters[i].water_used_at_reset =
            (i <= 2) ? fctx.total_water_used : fctx.total_production_water;
        fctx.filters[i].time_percentage = 100;
        fctx.filters[i].effective_percentage = 100;
        fctx.filters[i].used_liters = 0;
        fctx.filters[i].last_reset_time = reset_time;  // 更新为本次重置时间
        fctx.filters[i].replacement_needed = false;
    }
    // 保留历史总用水量和总制水量（已在force_commit中更新，跨滤芯重置累积，不因换芯清零）
    // 统一计算水量百分比（percentage 由 recalc 基于基线计算，= 100%）
    recalc_water_percentages_locked();

    fctx.save_needed = true;
    esp_err_t ret = save_to_nvs_locked();

    LOCK_GIVE();

    ESP_LOGI(TAG, "所有滤芯已重置");
    return ret;
}

/**
 * @brief 批量设置所有滤芯容量（一次NVS写入）
 * @param capacities 容量数组，长度必须为FILTER_COUNT
 * @return ESP_OK 成功
 */
esp_err_t filter_mgr_set_all_filter_capacity(const uint32_t capacities[FILTER_COUNT])
{
    if (!capacities) {
        return ESP_ERR_INVALID_ARG;
    }

    LOCK_GET(100);

    for (int i = 0; i < FILTER_COUNT; i++) {
        fctx.filters[i].total_liters = capacities[i];
    }
    // 统一重新计算水量百分比（前三级用总用水量减基线，后两级用总制水量减基线）
    recalc_water_percentages_locked();

    for (int i = 0; i < FILTER_COUNT; i++) {
        fctx.filters[i].effective_percentage =
            (fctx.filters[i].percentage < fctx.filters[i].time_percentage) ?
            fctx.filters[i].percentage : fctx.filters[i].time_percentage;
        fctx.filters[i].replacement_needed = (fctx.filters[i].effective_percentage < 10);
    }

    fctx.save_needed = true;
    esp_err_t ret = save_to_nvs_locked();

    LOCK_GIVE();

    ESP_LOGI(TAG, "所有滤芯容量已批量更新，RO膜: %lu 升", capacities[FILTER_RO_MEMBRANE]);
    return ret;
}

esp_err_t filter_mgr_set_all_filter_times(const uint32_t time_hours[FILTER_COUNT])
{
    if (!time_hours) {
        return ESP_ERR_INVALID_ARG;
    }

    LOCK_GET(100);

    for (int i = 0; i < FILTER_COUNT; i++) {
        if (time_hours[i] > 0) {
            fctx.filters[i].time_limit_hours = time_hours[i];
        }
    }

    update_filter_time_percentage_locked();
    fctx.save_needed = true;
    esp_err_t ret = save_to_nvs_locked();

    LOCK_GIVE();

    ESP_LOGI(TAG, "所有滤芯时间寿命已批量更新");
    return ret;
}

const char* filter_mgr_get_filter_name(filter_type_t filter_type)
{
    if (filter_type < FILTER_COUNT) {
        return filter_names[filter_type];
    }
    return "未知滤芯";
}

bool filter_mgr_any_filter_needs_replacement(void)
{
    // 内部调用，调用方必须已持有LOCK_GET（如filter_mgr_get_filters_status L754）
    // 不应从外部直接调用（无锁保护）
    for (int i = 0; i < FILTER_COUNT; i++) {
        if (fctx.filters[i].replacement_needed ||
            fctx.filters[i].percentage < 10) {
            return true;
        }
    }
    return false;
}

// ==================== 制水速率 ====================

esp_err_t filter_mgr_set_production_rate(float lph)
{
    if (!isfinite(lph) || lph <= 0.0f) {
        return ESP_ERR_INVALID_ARG;
    }
    LOCK_GET(50);
    fctx.production_rate_lph = lph;
    LOCK_GIVE();
    ESP_LOGI(TAG, "RO制水速率设置: %.1f L/h", lph);
    return ESP_OK;
}

float filter_mgr_get_production_rate(void)
{
    float rate;
    LOCK_GET(50);
    rate = fctx.production_rate_lph;
    LOCK_GIVE();
    return rate;
}

// ==================== 周期保存 ====================

/**
 * @brief 周期性保存滤芯数据到NVS
 * @note 仅在数据有变化时写入，避免频繁写入Flash
 *       保存失败时save_needed保持true，下次继续尝试
 *       连续失败3次后输出告警
 * @return true 执行了保存且成功
 */
bool filter_mgr_periodic_save(void)
{
    if (!fctx.save_needed) {
        return false;
    }

    LOCK_GET(100);

    if (!fctx.save_needed) {
        LOCK_GIVE();
        return false;
    }

    esp_err_t err = save_to_nvs_locked();
    bool success = (err == ESP_OK);

    LOCK_GIVE();

    if (!success) {
        ESP_LOGW(TAG, "周期性保存失败(%d次): %s", fctx.save_fail_count, esp_err_to_name(err));
    }

    return success;
}

esp_err_t filter_mgr_force_save(void)
{
    if (!fctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    LOCK_GET(500);

    esp_err_t err = save_to_nvs_locked();

    LOCK_GIVE();

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "强制保存失败: %s", esp_err_to_name(err));
    }
    return err;
}
