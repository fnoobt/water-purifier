/**
 * @file history_logger.c
 * @brief 历史记录日志模块实现
 * @note 记录状态变化、停止、冲洗等事件，支持50条记录和每日统计
 */

#include "history_logger.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <stdlib.h>

static const char *TAG = "HISTORY";

// ==================== NVS命名空间 ====================

#define NVS_NAMESPACE_HISTORY   "history"
#define NVS_NAMESPACE_DAILY     "daily_stats"

// 最大假日期天数（约3年），超过后循环使用
#define MAX_BOOT_DAYS           1000

// 每日统计最大保留天数（防止NVS累积写满，24KB分区空间紧张，30→14）
#define DAILY_STATS_MAX_RETAIN_DAYS  14

// ==================== 私有变量 ====================

static struct {
    bool initialized;
    history_record_t records[HISTORY_MAX_RECORDS];
    uint32_t record_count;
    uint32_t write_index;
    daily_stats_t today;
    SemaphoreHandle_t mutex;
    bool history_dirty;             // 历史记录脏标志
    bool daily_stats_dirty;         // 每日统计脏标志
    uint64_t last_save_time;        // 上次保存时间（esp_timer，微秒）
} ctx = {
    .initialized = false,
    .record_count = 0,
    .write_index = 0,
};

// ==================== 事件名称 ====================

static const char* const event_names[] = {
    [HISTORY_EVENT_STATE_CHANGE] = "状态变化",
    [HISTORY_EVENT_PRODUCTION_START] = "开始制水",
    [HISTORY_EVENT_PRODUCTION_END] = "结束制水",
    [HISTORY_EVENT_FLUSH_START] = "开始冲洗",
    [HISTORY_EVENT_FLUSH_END] = "结束冲洗",
    [HISTORY_EVENT_WATER_SHORTAGE] = "缺水",
    [HISTORY_EVENT_WATER_RESTORE] = "水恢复",
    [HISTORY_EVENT_TANK_FULL] = "水满",
    [HISTORY_EVENT_LEAK_ALARM] = "漏水报警",
    [HISTORY_EVENT_STOP] = "停止",
    [HISTORY_EVENT_STOP_CLEAR] = "停止清除",
    [HISTORY_EVENT_MAINTENANCE] = "维护提醒",
    [HISTORY_EVENT_MANUAL_CONTROL] = "手动控制",
    [HISTORY_EVENT_SYSTEM_START] = "系统启动",
};

// ==================== 私有函数 ====================

/**
 * @brief 生成安全的NVS日期key
 * @param date_val 日期值（YYYYMMDD格式或boot_day偏移）
 * @param buffer 输出缓冲区
 * @param buffer_size 缓冲区大小
 * @note NTP同步时使用真实日期（9字符），未同步时使用boot_day格式（最多5字符）
 */
static void make_date_key(uint32_t date_val, char *buffer, size_t buffer_size)
{
    // 真实日期格式：YYYYMMDD（8位数字），key为"dYYYYMMDD"（9字符）
    // 假日期格式：boot_day偏移（<=MAX_BOOT_DAYS），key为"b%03u"（最多5字符）
    if (date_val >= 20000101 && date_val <= 20991231) {
        // 真实日期范围，使用"d"前缀
        snprintf(buffer, buffer_size, "d%08lu", date_val);
    } else {
        // boot_day格式，使用"b"前缀（循环使用防止溢出）
        uint32_t boot_day = date_val % MAX_BOOT_DAYS;
        snprintf(buffer, buffer_size, "b%03lu", boot_day);
    }
}

/**
 * @brief 获取今日日期值
 * @return NTP同步时返回YYYYMMDD格式；未同步时返回boot_day偏移（循环计数）
 * @note boot_day格式确保NVS key永远不超过5字符，长时间运行安全
 */
static uint32_t get_today_date(void)
{
    time_t now = time(NULL);
    if (now > (time_t)1577836800UL) {  // 2020-01-01前视为NTP未同步
        // NTP已同步，使用真实日期
        struct tm tm_now;
        localtime_r(&now, &tm_now);
        // 确保年份在有效范围内（2000-2099）
        if (tm_now.tm_year >= 100 && tm_now.tm_year < 200) {
            return (uint32_t)((tm_now.tm_year + 1900) * 10000 +
                              (tm_now.tm_mon + 1) * 100 + tm_now.tm_mday);
        }
    }
    // NTP未同步或时间异常，使用启动天数计数（循环防止溢出）
    uint64_t uptime_us = esp_timer_get_time();
    uint32_t days_since_boot = (uint32_t)(uptime_us / 86400000000ULL);
    // 循环计数，确保key永远有效
    return days_since_boot % MAX_BOOT_DAYS;
}

// 标准NVS为写穿模式：nvs_set_* 立即写入flash，nvs_commit 是空操作恒返回OK，
// 必须检查set返回值——否则NVS写满时数据静默丢失且调用方误清脏标志
static esp_err_t save_to_nvs(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE_HISTORY, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    // 保存记录数量和写入索引
    esp_err_t set_err = nvs_set_u32(handle, "count", ctx.record_count);
    esp_err_t e = nvs_set_u32(handle, "index", ctx.write_index);
    if (set_err == ESP_OK) set_err = e;

    // 保存记录数据
    e = nvs_set_blob(handle, "records", ctx.records, sizeof(ctx.records));
    if (set_err == ESP_OK) set_err = e;

    e = nvs_commit(handle);
    nvs_close(handle);
    if (set_err == ESP_OK) set_err = e;
    if (set_err != ESP_OK) {
        ESP_LOGW(TAG, "历史记录NVS写入失败: %s（脏标志保留，将重试）", esp_err_to_name(set_err));
    }
    return set_err;
}

static void load_from_nvs(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_HISTORY, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    esp_err_t err;
    err = nvs_get_u32(handle, "count", &ctx.record_count);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "NVS中无历史记录count，使用默认值");
    }
    err = nvs_get_u32(handle, "index", &ctx.write_index);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "NVS中无历史记录index，使用默认值");
    }

    size_t len = sizeof(ctx.records);
    err = nvs_get_blob(handle, "records", ctx.records, &len);
    if (err != ESP_OK) {
        ESP_LOGD(TAG, "NVS中无历史记录blob，使用默认值");
    } else if (len != sizeof(ctx.records)) {
        ESP_LOGW(TAG, "历史记录blob大小不匹配: 期望%zu, 实际%zu", sizeof(ctx.records), len);
    }

    nvs_close(handle);
}

/**
 * @brief 保存指定日期的每日统计（不依赖ctx.today，用于跨天结算昨日）
 * @note 假定已持有ctx.mutex
 */
static esp_err_t save_daily_entry_locked(const daily_stats_t *stats)
{
    // date=0是boot_day第0天的有效key（"b000"），不能拒绝
    if (!stats) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE_DAILY, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    char key[12];
    make_date_key(stats->date, key, sizeof(key));
    err = nvs_set_blob(handle, key, stats, sizeof(daily_stats_t));

    esp_err_t ce = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) err = ce;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "每日统计NVS写入失败(%s): %s（脏标志保留，将重试）",
                 key, esp_err_to_name(err));
    }
    return err;
}

static esp_err_t save_daily_to_nvs(void)
{
    return save_daily_entry_locked(&ctx.today);
}

/**
 * @brief 读取指定日期的每日统计
 * @note 假定已持有ctx.mutex
 * @return ESP_OK找到并加载；ESP_ERR_NOT_FOUND无记录；其他为读取错误
 */
static esp_err_t load_daily_entry_locked(uint32_t date, daily_stats_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_DAILY, NVS_READONLY, &handle) != ESP_OK) {
        return ESP_ERR_NOT_FOUND;
    }

    char key[12];
    make_date_key(date, key, sizeof(key));
    size_t len = sizeof(daily_stats_t);
    daily_stats_t loaded;
    esp_err_t err = nvs_get_blob(handle, key, &loaded, &len);
    nvs_close(handle);

    if (err == ESP_OK && len == sizeof(daily_stats_t) && loaded.date == date) {
        memcpy(out, &loaded, sizeof(daily_stats_t));
        return ESP_OK;
    }
    return (err == ESP_OK) ? ESP_ERR_INVALID_SIZE : err;
}

/**
 * @brief 跨天结算：先保存昨日，再切换/加载新日期
 * @note 假定已持有ctx.mutex。保存失败时保留昨日RAM/date/dirty，不删除任何key，
 *       返回错误供调用方重试；成功后才切换日期。
 * @param new_date 新日期
 * @param saved_out 输出：是否实际写入昨日数据（可为NULL）
 * @return ESP_OK成功（含昨日无数据无需保存）；其他=昨日保存失败，日期未切换
 */
static esp_err_t rollover_day_locked(uint32_t new_date, bool *saved_out)
{
    if (saved_out) *saved_out = false;
    if (ctx.today.date == new_date) {
        return ESP_OK;
    }

    bool has_data = (ctx.today.production_sec > 0 ||
                     ctx.today.flush_count > 0 ||
                     ctx.today.tds_sample_count > 0);

    if (has_data) {
        esp_err_t err = save_daily_entry_locked(&ctx.today);
        if (err != ESP_OK) {
            return err;  // 保留昨日数据与dirty，下次重试
        }
        if (saved_out) *saved_out = true;
        ESP_LOGI(TAG, "跨天保存昨日统计: 制水%lu秒, 冲洗%lu次, TDS样本%u",
                 (unsigned long)ctx.today.production_sec,
                 (unsigned long)ctx.today.flush_count,
                 ctx.today.tds_sample_count);
    }

    // 切换到新日期：若新日期已有NVS记录则加载，避免覆盖已有数据
    daily_stats_t fresh = {0};
    fresh.date = new_date;
    if (load_daily_entry_locked(new_date, &fresh) != ESP_OK) {
        memset(&fresh, 0, sizeof(fresh));
        fresh.date = new_date;
    }

    ctx.today = fresh;
    ctx.daily_stats_dirty = false;
    return ESP_OK;
}

/**
 * @brief 清理超过保留期限的每日统计NVS key
 * @note 仅清理真实日期key（"dYYYYMMDD"格式），boot_day key（"bXXX"）不受影响
 *       在跨天时调用（约每天一次），逐日尝试删除最近一年内的过期key
 *       nvs_erase_key对不存在的key返回NOT_FOUND，开销极低
 */
static void cleanup_old_daily_stats(void)
{
    // 计算保留截止日期（当前日期 - 保留天数）
    time_t now = time(NULL);
    if (now <= (time_t)1577836800UL) {
        return;  // NTP未同步，无法计算日期
    }
    struct tm tm_cutoff;
    localtime_r(&now, &tm_cutoff);
    tm_cutoff.tm_mday -= DAILY_STATS_MAX_RETAIN_DAYS;
    mktime(&tm_cutoff);  // 规范化（自动处理跨月/跨年）
    uint32_t cutoff_date = (uint32_t)((tm_cutoff.tm_year + 1900) * 10000 +
                                      (tm_cutoff.tm_mon + 1) * 100 + tm_cutoff.tm_mday);

    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_DAILY, NVS_READWRITE, &handle) != ESP_OK) {
        return;
    }

    // 从当前日期向前扫描365天，删除早于截止日期的key
    // 注意：必须从保留天数+1开始（首个过期日）。若从保留天数开始，
    // 首日即等于截止日期会立即触发break，导致清理永远不生效（2026-09-24修复）
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    int cleaned = 0;

    for (int i = DAILY_STATS_MAX_RETAIN_DAYS + 1; i < DAILY_STATS_MAX_RETAIN_DAYS + 366; i++) {
        struct tm tm_old = tm_now;
        tm_old.tm_mday -= i;
        mktime(&tm_old);

        // 仅处理有效年份范围
        int year = tm_old.tm_year + 1900;
        if (year < 2000 || year > 2099) continue;

        uint32_t date = (uint32_t)(year * 10000 + (tm_old.tm_mon + 1) * 100 + tm_old.tm_mday);
        if (date >= cutoff_date) break;  // 防御：理论上不会触发（起始日已过期）

        char key[12];
        make_date_key(date, key, sizeof(key));
        esp_err_t err = nvs_erase_key(handle, key);
        if (err == ESP_OK) {
            cleaned++;
        }
        // ESP_ERR_NVS_NOT_FOUND 表示该日期无记录，正常跳过
    }

    if (cleaned > 0) {
        nvs_commit(handle);
        ESP_LOGI(TAG, "清理过期每日统计: %d条（保留%d天）",
                 cleaned, DAILY_STATS_MAX_RETAIN_DAYS);
    }

    nvs_close(handle);
}

static void load_today_from_nvs(void)
{
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_DAILY, NVS_READONLY, &handle) != ESP_OK) {
        return;
    }

    char key[12];
    make_date_key(ctx.today.date, key, sizeof(key));

    size_t len = sizeof(daily_stats_t);
    daily_stats_t loaded;
    if (nvs_get_blob(handle, key, &loaded, &len) == ESP_OK && len == sizeof(daily_stats_t) && loaded.date == ctx.today.date) {
        memcpy(&ctx.today, &loaded, sizeof(daily_stats_t));
        ESP_LOGI(TAG, "加载今日统计: 制水%lu秒, 冲洗%lu次",
                 ctx.today.production_sec, ctx.today.flush_count);
    } else if (len != sizeof(daily_stats_t)) {
        ESP_LOGW(TAG, "每日统计blob大小不匹配: 期望%zu, 实际%zu", sizeof(daily_stats_t), len);
    }

    nvs_close(handle);
}

// ==================== 公共接口实现 ====================

esp_err_t history_logger_init(void)
{
    if (ctx.initialized) {
        return ESP_OK;
    }

    ctx.mutex = xSemaphoreCreateMutex();
    if (!ctx.mutex) {
        ESP_LOGE(TAG, "创建互斥锁失败");
        return ESP_ERR_NO_MEM;
    }

    /* 在锁保护下加载数据（确保与其他任务访问一致） */
    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        memset(ctx.records, 0, sizeof(ctx.records));
        load_from_nvs();

        memset(&ctx.today, 0, sizeof(daily_stats_t));
        ctx.today.date = get_today_date();
        load_today_from_nvs();

        ctx.last_save_time = esp_timer_get_time();
        ctx.initialized = true;
        xSemaphoreGive(ctx.mutex);
    } else {
        ESP_LOGE(TAG, "获取互斥锁超时");
        vSemaphoreDelete(ctx.mutex);
        ctx.mutex = NULL;
        return ESP_ERR_TIMEOUT;
    }

    return ESP_OK;
}

esp_err_t history_logger_deinit(void)
{
    if (!ctx.initialized) {
        return ESP_OK;
    }

    // 反初始化前保存所有dirty数据，防止丢失
    if (ctx.mutex && xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (ctx.history_dirty) {
            ESP_LOGI(TAG, "反初始化时保存历史记录");
            save_to_nvs();
        }
        if (ctx.daily_stats_dirty) {
            ESP_LOGI(TAG, "反初始化时保存每日统计");
            save_daily_to_nvs();
        }
        xSemaphoreGive(ctx.mutex);
    } else {
        ESP_LOGW(TAG, "deinit: mutex获取失败，脏数据可能丢失");
    }

    if (ctx.mutex) {
        vSemaphoreDelete(ctx.mutex);
        ctx.mutex = NULL;
    }

    ctx.initialized = false;
    return ESP_OK;
}

esp_err_t history_add_record(history_event_type_t type, uint8_t state_from,
                              uint8_t state_to, float value1, float value2,
                              const char *description)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    history_record_t *record = &ctx.records[ctx.write_index];
    record->timestamp = esp_timer_get_time();
    record->type = type;
    record->state_from = state_from;
    record->state_to = state_to;
    record->value1 = value1;
    record->value2 = value2;

    if (description) {
        strncpy(record->description, description, sizeof(record->description) - 1);
        record->description[sizeof(record->description) - 1] = '\0';
    } else {
        record->description[0] = '\0';
    }

    ctx.write_index = (ctx.write_index + 1) % HISTORY_MAX_RECORDS;
    if (ctx.record_count < HISTORY_MAX_RECORDS) {
        ctx.record_count++;
    }

    // 在mutex内标记脏数据，避免与周期保存任务竞态
    ctx.history_dirty = true;

    xSemaphoreGive(ctx.mutex);

    ESP_LOGI(TAG, "记录事件: %s", event_names[type]);

    return ESP_OK;
}

esp_err_t history_log_state_change(uint8_t from, uint8_t to)
{
    return history_add_record(HISTORY_EVENT_STATE_CHANGE, from, to, 0, 0, NULL);
}

esp_err_t history_log_production_start(void)
{
    return history_add_record(HISTORY_EVENT_PRODUCTION_START, 0, 0, 0, 0, NULL);
}

esp_err_t history_log_production_end(uint32_t duration_sec)
{
    // 更新每日统计
    history_update_daily_production(duration_sec);
    return history_add_record(HISTORY_EVENT_PRODUCTION_END, 0, 0, (float)duration_sec, 0, NULL);
}

esp_err_t history_log_flush_start(void)
{
    return history_add_record(HISTORY_EVENT_FLUSH_START, 0, 0, 0, 0, NULL);
}

esp_err_t history_log_flush_end(uint32_t duration_sec)
{
    // 更新每日统计
    history_increment_daily_flush();
    return history_add_record(HISTORY_EVENT_FLUSH_END, 0, 0, (float)duration_sec, 0, NULL);
}

esp_err_t history_log_stop(uint8_t stop_type, const char *description)
{
    return history_add_record(HISTORY_EVENT_STOP, stop_type, 0, 0, 0, description);
}

esp_err_t history_log_leak_alarm(void)
{
    return history_add_record(HISTORY_EVENT_LEAK_ALARM, 0, 0, 0, 0, NULL);
}

uint32_t history_get_count(void)
{
    uint32_t count = 0;
    if (ctx.mutex && xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        count = ctx.record_count;
        xSemaphoreGive(ctx.mutex);
    } else {
        count = ctx.record_count;  // 降级处理
    }
    return count;
}

uint32_t history_get_records(history_record_t *records, uint32_t max_count)
{
    if (!records || max_count == 0) {
        return 0;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return 0;
    }

    uint32_t count = (ctx.record_count < max_count) ? ctx.record_count : max_count;

    // 从最新的记录开始复制
    uint32_t start_index = (ctx.write_index + HISTORY_MAX_RECORDS - count) % HISTORY_MAX_RECORDS;
    for (uint32_t i = 0; i < count; i++) {
        uint32_t idx = (start_index + i) % HISTORY_MAX_RECORDS;
        memcpy(&records[i], &ctx.records[idx], sizeof(history_record_t));
    }

    xSemaphoreGive(ctx.mutex);

    return count;
}

esp_err_t history_clear_all(void)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    // 先清除NVS（在内存清除之前），确保即使重启也不会加载旧记录
    // 如果NVS清除失败，仍然清除内存（保持一致性），但返回错误
    esp_err_t nvs_err = ESP_FAIL;  // 默认失败：若nvs_open成功才可能被覆盖
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_HISTORY, NVS_READWRITE, &handle) == ESP_OK) {
        nvs_err = nvs_erase_all(handle);
        if (nvs_err == ESP_OK) {
            nvs_err = nvs_commit(handle);
        }
        nvs_close(handle);
    } else {
        ESP_LOGW(TAG, "history_clear_all: NVS打开失败");
    }

    // 清除内存中的记录（无论NVS是否成功，都要清除以保持一致）
    memset(ctx.records, 0, sizeof(ctx.records));
    ctx.record_count = 0;
    ctx.write_index = 0;
    ctx.history_dirty = false;  // NVS已清除，无需再保存

    xSemaphoreGive(ctx.mutex);

    if (nvs_err != ESP_OK) {
        ESP_LOGW(TAG, "历史记录NVS清除失败: %s，内存已清除", esp_err_to_name(nvs_err));
        return nvs_err;
    }

    ESP_LOGI(TAG, "历史记录已清除（内存+NVS）");
    return ESP_OK;
}

// ==================== 每日统计实现 ====================

esp_err_t history_update_daily_production(uint32_t seconds)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    // 跨天先结算昨日；保存失败时保留昨日数据，不用今天的数据污染昨日
    uint32_t today = get_today_date();
    if (ctx.today.date != today) {
        esp_err_t err = rollover_day_locked(today, NULL);
        if (err != ESP_OK) {
            xSemaphoreGive(ctx.mutex);
            return err;
        }
    }

    ctx.today.production_sec += seconds;
    ctx.daily_stats_dirty = true;

    xSemaphoreGive(ctx.mutex);
    return ESP_OK;
}

esp_err_t history_increment_daily_flush(void)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint32_t today = get_today_date();
    if (ctx.today.date != today) {
        esp_err_t err = rollover_day_locked(today, NULL);
        if (err != ESP_OK) {
            xSemaphoreGive(ctx.mutex);
            return err;
        }
    }

    ctx.today.flush_count++;
    ctx.daily_stats_dirty = true;

    xSemaphoreGive(ctx.mutex);
    return ESP_OK;
}

esp_err_t history_update_daily_tds(float tds_in, float tds_out)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint32_t today = get_today_date();
    if (ctx.today.date != today) {
        esp_err_t err = rollover_day_locked(today, NULL);
        if (err != ESP_OK) {
            xSemaphoreGive(ctx.mutex);
            return err;
        }
    }

    // 更新移动平均（指数平滑）
    if (ctx.today.tds_sample_count < UINT16_MAX) {
        ctx.today.tds_sample_count++;
    }
    // 计算alpha：防止除零（count为0时退化为简单赋值）
    uint16_t count = ctx.today.tds_sample_count;
    float alpha = (count > 0) ? (1.0f / (float)count) : 1.0f;
    if (alpha < 0.0005f) {
        // 样本数超过2000时，使用固定alpha确保平均值仍能响应新数据
        alpha = 0.0005f;  // 每2000次采样权重为1
    }
    ctx.today.tds_in_avg = ctx.today.tds_in_avg * (1 - alpha) + tds_in * alpha;
    ctx.today.tds_out_avg = ctx.today.tds_out_avg * (1 - alpha) + tds_out * alpha;
    ctx.daily_stats_dirty = true;

    xSemaphoreGive(ctx.mutex);
    return ESP_OK;
}

/**
 * @brief 周期保存历史记录和每日统计（脏数据 + 节流）
 * @param min_interval_sec 最小保存间隔（秒）
 * @return true 执行了保存
 */
esp_err_t history_logger_force_save(void)
{
    if (!ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        ESP_LOGE(TAG, "force_save: mutex获取超时");
        return ESP_ERR_TIMEOUT;
    }
    // 先处理跨天：成功保存昨日后才切换，避免把昨日数据写成今日/丢失
    esp_err_t rerr = rollover_day_locked(get_today_date(), NULL);
    esp_err_t err1 = save_to_nvs();
    esp_err_t err2 = ESP_OK;
    if (rerr != ESP_OK) {
        err2 = rerr;  // 昨日保存失败，保留daily_stats_dirty待重试
    } else if (ctx.daily_stats_dirty) {
        err2 = save_daily_to_nvs();
    }
    // 仅保存成功才清除脏标志，失败保留以便重试
    if (err1 == ESP_OK) {
        ctx.history_dirty = false;
    }
    if (rerr == ESP_OK && err2 == ESP_OK) {
        ctx.daily_stats_dirty = false;
    }
    xSemaphoreGive(ctx.mutex);
    return (err1 != ESP_OK) ? err1 : err2;
}

// ==================== NVS整理备份/恢复 ====================

// 备份条数上限：14天真实日期 + bXXX回退键，40条充裕
#define DAILY_STATS_BACKUP_MAX  40

esp_err_t history_logger_backup_all_daily_stats(daily_stats_backup_t **out_entries, uint32_t *out_count)
{
    if (!out_entries || !out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_entries = NULL;
    *out_count = 0;

    daily_stats_backup_t *buf = calloc(DAILY_STATS_BACKUP_MAX, sizeof(daily_stats_backup_t));
    if (!buf) {
        ESP_LOGE(TAG, "每日统计备份内存分配失败");
        return ESP_ERR_NO_MEM;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE_DAILY, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        free(buf);
        // 命名空间不存在视为空备份（新设备），不算错误
        return (err == ESP_ERR_NVS_NOT_FOUND) ? ESP_OK : err;
    }

    uint32_t count = 0;
    bool overflow = false;
    bool corrupted = false;
    nvs_iterator_t it = NULL;
    esp_err_t res = nvs_entry_find(NVS_DEFAULT_PART_NAME, NVS_NAMESPACE_DAILY, NVS_TYPE_BLOB, &it);
    while (res == ESP_OK) {
        if (count >= DAILY_STATS_BACKUP_MAX) {
            overflow = true;
            break;
        }
        nvs_entry_info_t info;
        if (nvs_entry_info(it, &info) == ESP_OK) {
            size_t len = sizeof(daily_stats_t);
            if (nvs_get_blob(handle, info.key, &buf[count].stats, &len) == ESP_OK &&
                len == sizeof(daily_stats_t)) {
                strlcpy(buf[count].key, info.key, sizeof(buf[count].key));
                count++;
            } else {
                ESP_LOGE(TAG, "每日统计键损坏: %s (len=%zu)，中止备份（分区未动）", info.key, len);
                corrupted = true;
                break;
            }
        }
        res = nvs_entry_next(&it);
    }
    nvs_release_iterator(it);
    nvs_close(handle);

    if (overflow || corrupted) {
        free(buf);
        *out_entries = NULL;
        *out_count = 0;
        return corrupted ? ESP_ERR_INVALID_STATE : ESP_ERR_NO_MEM;
    }

    if (count == 0) {
        free(buf);
        buf = NULL;
    }
    *out_entries = buf;
    *out_count = count;
    ESP_LOGI(TAG, "每日统计已备份 %lu 条到内存", (unsigned long)count);
    return ESP_OK;
}

esp_err_t history_logger_restore_daily_stats(const daily_stats_backup_t *entries, uint32_t count)
{
    if (!entries || count == 0) {
        return ESP_OK;
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE_DAILY, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "每日统计恢复: NVS打开失败: %s", esp_err_to_name(err));
        return err;
    }

    uint32_t written = 0;
    esp_err_t set_err = ESP_OK;
    for (uint32_t i = 0; i < count; i++) {
        esp_err_t we = nvs_set_blob(handle, entries[i].key, &entries[i].stats, sizeof(daily_stats_t));
        if (we == ESP_OK) {
            written++;
        } else {
            if (set_err == ESP_OK) set_err = we;
            ESP_LOGW(TAG, "每日统计恢复失败: %s (%s)", entries[i].key, esp_err_to_name(we));
        }
    }
    err = nvs_commit(handle);
    nvs_close(handle);

    ESP_LOGI(TAG, "每日统计已恢复 %lu/%lu 条", (unsigned long)written, (unsigned long)count);
    if (set_err != ESP_OK) return set_err;
    if (written != count) return ESP_FAIL;
    return err;
}

bool history_periodic_save(uint32_t min_interval_sec)
{
    if (!ctx.initialized) {
        return false;
    }

    uint64_t now_us = esp_timer_get_time();
    uint64_t elapsed_sec = (now_us - ctx.last_save_time) / 1000000ULL;
    uint32_t today = get_today_date();
    bool due = (min_interval_sec == 0) || (elapsed_sec >= min_interval_sec);
    bool did_save = false;

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return false;  // mutex获取失败，跳过本次保存
    }

    // 1. 跨天结算：先保存昨日，成功后才切换；失败保留昨日数据等待重试
    bool date_changed = (ctx.today.date != today);
    bool rollover_ok = true;
    if (date_changed) {
        bool saved_yesterday = false;
        esp_err_t rerr = rollover_day_locked(today, &saved_yesterday);
        if (rerr != ESP_OK) {
            rollover_ok = false;
            ESP_LOGW(TAG, "跨天结算失败，保留昨日统计待重试: %s", esp_err_to_name(rerr));
        } else if (saved_yesterday) {
            did_save = true;
        }
        // 清理过期数据与跨天结算分离，仅在成功切换后执行
        if (rollover_ok) {
            cleanup_old_daily_stats();
        }
    }

    // 2. 历史记录：脏且到期（force时min_interval=0）才保存
    if (ctx.history_dirty && (due || date_changed)) {
        if (save_to_nvs() == ESP_OK) {
            ctx.history_dirty = false;
            did_save = true;
            ESP_LOGD(TAG, "历史记录已保存（节流间隔%lu秒）", min_interval_sec);
        }
    }

    // 3. 今日统计：跨天保存失败时不得把昨日数据当作今日写入
    if (rollover_ok && ctx.daily_stats_dirty && due) {
        bool has_data = (ctx.today.production_sec > 0 ||
                         ctx.today.flush_count > 0 ||
                         ctx.today.tds_sample_count > 0);
        if (has_data && save_daily_to_nvs() == ESP_OK) {
            ctx.daily_stats_dirty = false;
            did_save = true;
        }
    }

    if (did_save) {
        ctx.last_save_time = now_us;
    }
    xSemaphoreGive(ctx.mutex);

    return did_save;
}

esp_err_t history_get_today_stats(daily_stats_t *stats)
{
    if (!stats) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    // 检查日期变化：查询不得无声清零；保存失败时返回错误，保留昨日数据
    uint32_t today = get_today_date();
    if (ctx.today.date != today) {
        esp_err_t err = rollover_day_locked(today, NULL);
        if (err != ESP_OK) {
            xSemaphoreGive(ctx.mutex);
            ESP_LOGW(TAG, "获取今日统计: 跨天结算失败: %s", esp_err_to_name(err));
            return err;
        }
    }

    memcpy(stats, &ctx.today, sizeof(daily_stats_t));
    xSemaphoreGive(ctx.mutex);
    return ESP_OK;
}

uint32_t history_get_recent_stats(daily_stats_t *stats, uint32_t max_days)
{
    if (!stats || max_days == 0) {
        return 0;
    }

    // 仅在复制内存数据时持有mutex，NVS读取在锁外进行（NVS有内部线程安全机制）
    uint32_t today;
    if (xSemaphoreTake(ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return 0;
    }
    memcpy(&stats[0], &ctx.today, sizeof(daily_stats_t));
    today = ctx.today.date;
    xSemaphoreGive(ctx.mutex);

    uint32_t count = 1;

    // NVS读取不需要持有mutex：读取的是持久化数据，不受内存并发修改影响
    nvs_handle_t handle;
    if (nvs_open(NVS_NAMESPACE_DAILY, NVS_READONLY, &handle) != ESP_OK) {
        return 1;  // 仅有今日数据
    }

    /* 生成前几天的key（使用真正的日期运算，正确处理跨月/跨年边界）
     * 仅在NTP同步时有效（YYYYMMDD格式），boot_day模式下按天数递减 */
    for (uint32_t i = 1; i < max_days && count < max_days; i++) {
        char key[12];
        uint32_t prev_date;

        if (today >= 20000101 && today <= 20991231) {
            // NTP同步的真实日期：用time_t运算正确减去i天
            time_t now = time(NULL);
            struct tm tm_prev;
            localtime_r(&now, &tm_prev);
            tm_prev.tm_mday -= (int)i;  // 允许负数，mktime自动规范化
            mktime(&tm_prev);           // 规范化（如3月1日-1→2月28日）
            prev_date = (uint32_t)((tm_prev.tm_year + 1900) * 10000 +
                                   (tm_prev.tm_mon + 1) * 100 + tm_prev.tm_mday);
        } else {
            // boot_day模式：简单递减
            prev_date = today - i;
        }

        make_date_key(prev_date, key, sizeof(key));

        size_t len = sizeof(daily_stats_t);
        if (nvs_get_blob(handle, key, &stats[count], &len) == ESP_OK && len == sizeof(daily_stats_t)) {
            // 验证日期匹配（防止读取到错误的记录）
            if (stats[count].date == prev_date) {
                count++;
            }
        }
    }

    nvs_close(handle);
    return count;
}

// ==================== 调试接口 ====================

const char* history_get_event_name(history_event_type_t type)
{
    if (type < sizeof(event_names) / sizeof(event_names[0])) {
        return event_names[type];
    }
    return "未知";
}