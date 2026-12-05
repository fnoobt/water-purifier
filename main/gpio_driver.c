/**
 * @file gpio_driver.c
 * @brief GPIO驱动层实现 - 净水器系统输入输出控制
 */

#include "gpio_driver.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include <string.h>

static const char *TAG = "GPIO_DRIVER";

// ==================== 防抖配置 ====================
// 使用 gpio_config.h 中的 GPIO_DEBOUNCE_TIME_MS (50ms)

// ==================== 内部状态 ====================

// 防抖状态跟踪 (索引0=低压开关GPIO6, 1=压力桶开关GPIO7, 2=漏水传感器GPIO10)
static struct {
    uint64_t last_change_time[3];  // 上次状态变化时间(毫秒)
    int last_raw_state[3];         // 上次原始GPIO状态
    bool debounced_state[3];       // 已防抖的稳定状态
    bool first_read_done[3];       // 首次读取完成标志
} debounce_ctx = {0};

static struct {
    bool inlet_valve;       // 进水电磁阀
    bool waste_valve;       // 废水电磁阀
    bool return_valve;      // 回水电磁阀
    bool boost_pump;        // 增压泵
    bool led1;              // LED D4
    bool led2;              // LED D5
    uint8_t relay_trigger_level;  // 继电器触发电平 (0=低电平, 1=高电平)
    volatile bool emergency_active;  // 紧急停止锁定标志（set_*拒绝开启输出）
} output_state = {
    .inlet_valve = false,
    .waste_valve = false,
    .return_valve = false,
    .boost_pump = false,
    .led1 = false,
    .led2 = false,
    .relay_trigger_level = RELAY_TRIGGER_LEVEL_DEFAULT,
    .emergency_active = false
};

// 保护 output_state 的互斥锁（跨任务访问安全）
static SemaphoreHandle_t output_mutex = NULL;

// ==================== 继电器触发电平配置 ====================

esp_err_t gpio_driver_set_relay_trigger_level(uint8_t level)
{
    uint8_t new_level = (level == 0) ? 0 : 1;
    /* 必须获取mutex才能修改，拒绝无保护访问以避免竞态 */
    if (!output_mutex || xSemaphoreTake(output_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGE(TAG, "设置继电器触发电平失败：mutex获取超时");
        return ESP_ERR_TIMEOUT;
    }

    // 运行中切换极性会让已开启输出的硬件语义反转，必须全部关闭后再改
    if (output_state.inlet_valve || output_state.waste_valve ||
        output_state.return_valve || output_state.boost_pump) {
        xSemaphoreGive(output_mutex);
        ESP_LOGW(TAG, "拒绝运行中修改继电器触发电平：请先停止/待机");
        return ESP_ERR_INVALID_STATE;
    }

    output_state.relay_trigger_level = new_level;
    xSemaphoreGive(output_mutex);
    ESP_LOGI(TAG, "继电器触发电平设置为: %s", new_level ? "高电平" : "低电平");
    return ESP_OK;
}

uint8_t gpio_driver_get_relay_trigger_level(void)
{
    uint8_t level = RELAY_TRIGGER_LEVEL_DEFAULT;  // 默认值作为fallback
    if (output_mutex && xSemaphoreTake(output_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        level = output_state.relay_trigger_level;
        xSemaphoreGive(output_mutex);
    } else {
        /* 读取失败时返回默认值，避免返回不一致数据 */
        ESP_LOGW(TAG, "获取继电器触发电平失败：使用默认值");
    }
    return level;
}

// ==================== 输入初始化 ====================

esp_err_t gpio_driver_init_inputs(void)
{
    esp_err_t ret;

    // 配置低压开关 (GPIO6)
    ret = gpio_reset_pin(GPIO_LOW_PRESSURE_SWITCH);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_direction(GPIO_LOW_PRESSURE_SWITCH, GPIO_MODE_INPUT);
    if (ret != ESP_OK) return ret;
    gpio_set_pull_mode(GPIO_LOW_PRESSURE_SWITCH, GPIO_PULLUP_ONLY);

    // 配置压力桶压力开关 (GPIO7)
    ret = gpio_reset_pin(GPIO_TANK_PRESSURE_SWITCH);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_direction(GPIO_TANK_PRESSURE_SWITCH, GPIO_MODE_INPUT);
    if (ret != ESP_OK) return ret;
    gpio_set_pull_mode(GPIO_TANK_PRESSURE_SWITCH, GPIO_PULLUP_ONLY);

    // 配置漏水检测 (GPIO10)
    ret = gpio_reset_pin(GPIO_WATER_LEAK_SENSOR);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_direction(GPIO_WATER_LEAK_SENSOR, GPIO_MODE_INPUT);
    if (ret != ESP_OK) return ret;
    gpio_set_pull_mode(GPIO_WATER_LEAK_SENSOR, GPIO_PULLUP_ONLY);

    return ESP_OK;
}

// ==================== 输出初始化 ====================

/**
 * @brief 安全初始化单个继电器输出
 * @note 必须在启用输出方向前写入关闭电平，避免高触发继电器在上电配置阶段误动作
 */
static esp_err_t init_output_pin_safe(gpio_num_t pin, int inactive_level)
{
    esp_err_t ret = gpio_reset_pin(pin);
    if (ret != ESP_OK) return ret;

    ret = gpio_set_level(pin, inactive_level);  // 先写输出锁存
    if (ret != ESP_OK) return ret;

    return gpio_set_direction(pin, GPIO_MODE_OUTPUT);  // 再启用输出
}

esp_err_t gpio_driver_init_outputs(uint8_t relay_trigger_level)
{
    esp_err_t ret;

    // 首先创建输出状态互斥锁（确保后续访问都有保护）
    if (!output_mutex) {
        output_mutex = xSemaphoreCreateMutex();
        if (!output_mutex) {
            ESP_LOGE(TAG, "创建输出互斥锁失败");
            return ESP_ERR_NO_MEM;
        }
    }

    // 初始化阶段直接使用传入电平，毫秒级完成，无需等待运行时配置
    uint8_t trigger_level = relay_trigger_level ? 1 : 0;
    uint8_t inactive_level = trigger_level ? 0 : 1;

    if (xSemaphoreTake(output_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        output_state.relay_trigger_level = trigger_level;
        output_state.inlet_valve = false;
        output_state.waste_valve = false;
        output_state.return_valve = false;
        output_state.boost_pump = false;
        xSemaphoreGive(output_mutex);
    }

    static const gpio_num_t output_pins[] = {
        GPIO_INLET_VALVE, GPIO_WASTE_VALVE, GPIO_RETURN_VALVE, GPIO_BOOST_PUMP
    };
    for (size_t i = 0; i < sizeof(output_pins) / sizeof(output_pins[0]); i++) {
        ret = init_output_pin_safe(output_pins[i], inactive_level);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "输出GPIO %d 初始化失败: %s", output_pins[i], esp_err_to_name(ret));
            // 尽力保持已配置通道为关闭电平，避免部分通道处于有效电平
            for (size_t j = 0; j < i; j++) {
                gpio_set_level(output_pins[j], inactive_level);
            }
            vSemaphoreDelete(output_mutex);
            output_mutex = NULL;
            return ret;
        }
    }

    ESP_LOGD(TAG, "输出GPIO初始化完成 (触发电平: %s)",
             trigger_level ? "高电平" : "低电平");

    return ESP_OK;
}

// ==================== LED初始化 ====================

esp_err_t gpio_driver_init_leds(void)
{
    esp_err_t ret;

    // 配置LED D4 (GPIO12)
    ret = gpio_reset_pin(GPIO_LED_STATUS_1);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_direction(GPIO_LED_STATUS_1, GPIO_MODE_OUTPUT);
    if (ret != ESP_OK) return ret;
    gpio_set_level(GPIO_LED_STATUS_1, 0);

    // 配置LED D5 (GPIO13)
    ret = gpio_reset_pin(GPIO_LED_STATUS_2);
    if (ret != ESP_OK) return ret;
    ret = gpio_set_direction(GPIO_LED_STATUS_2, GPIO_MODE_OUTPUT);
    if (ret != ESP_OK) return ret;
    gpio_set_level(GPIO_LED_STATUS_2, 0);

    return ESP_OK;
}

// ==================== 反初始化 ====================

esp_err_t gpio_driver_deinit(void)
{
    // 释放输出状态互斥锁
    if (output_mutex) {
        vSemaphoreDelete(output_mutex);
        output_mutex = NULL;
    }

    // 重置防抖状态
    memset(&debounce_ctx, 0, sizeof(debounce_ctx));

    // 重置输出状态
    memset(&output_state, 0, sizeof(output_state));
    output_state.relay_trigger_level = RELAY_TRIGGER_LEVEL_DEFAULT;

    return ESP_OK;
}

// ==================== 输入读取函数 ====================

/**
 * @brief 防抖读取GPIO输入
 * @param pin GPIO引脚号
 * @param idx 防抖状态索引 (0=低压开关, 1=压力桶开关, 2=漏水传感器)
 * @return 防抖后的稳定状态 (true=低电平/开关闭合)
 * @note 首次读取时进行多次采样确认，避免启动时的电气噪声误判
 */
static bool debounced_read(gpio_num_t pin, int idx)
{
    int raw = gpio_get_level(pin);
    uint64_t now = esp_timer_get_time() / 1000;  // 毫秒时间戳

    // 首次读取：进行多次采样确认初始状态（避免启动噪声误判）
    if (!debounce_ctx.first_read_done[idx]) {
        // 快速采样3次确认状态一致
        int sample1 = gpio_get_level(pin);
        esp_rom_delay_us(1000);  // 等待1ms
        int sample2 = gpio_get_level(pin);
        esp_rom_delay_us(1000);
        int sample3 = gpio_get_level(pin);

        // 三次采样一致才认为初始状态稳定
        bool stable = (sample1 == sample2 && sample2 == sample3);
        int stable_value = stable ? sample1 : raw;

        debounce_ctx.last_raw_state[idx] = stable_value;
        debounce_ctx.debounced_state[idx] = (stable_value == 0);
        debounce_ctx.last_change_time[idx] = now;
        debounce_ctx.first_read_done[idx] = true;

        if (!stable) {
            // 样本不一致，标记为需要防抖确认（返回当前值但立即触发防抖逻辑）
            ESP_LOGW(TAG, "GPIO%d首次读取不稳定，样本=%d/%d/%d，等待防抖确认",
                     pin, sample1, sample2, sample3);
        }

        return (stable_value == 0);
    }

    // 检测到状态变化：记录变化时间和新状态
    if (raw != debounce_ctx.last_raw_state[idx]) {
        debounce_ctx.last_raw_state[idx] = raw;
        debounce_ctx.last_change_time[idx] = now;
    }
    // 状态稳定超过GPIO_DEBOUNCE_TIME_MS：更新防抖状态
    else if (now - debounce_ctx.last_change_time[idx] >= GPIO_DEBOUNCE_TIME_MS) {
        debounce_ctx.debounced_state[idx] = (raw == 0);
    }

    return debounce_ctx.debounced_state[idx];
}

bool gpio_driver_read_low_pressure(void)
{
    // 低电平表示有水（开关闭合），使用防抖逻辑
    return debounced_read(GPIO_LOW_PRESSURE_SWITCH, 0);
}

bool gpio_driver_read_tank_pressure(void)
{
    // 低电平表示需要制水（开关闭合，压力桶未满），使用防抖逻辑
    return debounced_read(GPIO_TANK_PRESSURE_SWITCH, 1);
}

bool gpio_driver_read_water_leak(void)
{
    // 低电平表示检测到漏水，使用防抖逻辑
    return debounced_read(GPIO_WATER_LEAK_SENSOR, 2);
}

esp_err_t gpio_driver_get_all_inputs(bool *low_pressure, bool *tank_pressure, bool *water_leak)
{
    if (low_pressure) *low_pressure = gpio_driver_read_low_pressure();
    if (tank_pressure) *tank_pressure = gpio_driver_read_tank_pressure();
    if (water_leak) *water_leak = gpio_driver_read_water_leak();
    return ESP_OK;
}

// ==================== 输出控制函数 ====================

/**
 * @brief 计算实际输出电平（使用缓存的触发电平避免竞态）
 * @param state 设备状态 (true=开启)
 * @param trigger_level 当前继电器触发电平
 * @return GPIO输出电平
 */
static inline int calc_output_level_with_trigger(bool state, uint8_t trigger_level)
{
    // 如果触发电平是高电平(1)：开启=1，关闭=0
    // 如果触发电平是低电平(0)：开启=0，关闭=1
    if (trigger_level) {
        return state ? 1 : 0;  // 高电平触发
    } else {
        return state ? 0 : 1;  // 低电平触发
    }
}

/**
 * @brief 安全获取继电器触发电平（用于输出计算）
 * @return 当前触发电平
 * @note 触发电平可能在运行时被修改（通过网页配置），修改频率很低。
 *       无锁读取可接受轻微竞态：极端情况下同一时刻的不同GPIO可能使用新旧值，
 *       但不会导致安全问题，最多一次操作使用旧配置后下次使用新配置。
 */
static inline uint8_t safe_get_trigger_level(void)
{
    uint8_t level = RELAY_TRIGGER_LEVEL_DEFAULT;  // 默认值作为fallback
    if (output_mutex && xSemaphoreTake(output_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        level = output_state.relay_trigger_level;
        xSemaphoreGive(output_mutex);
    }
    return level;
}

/**
 * @brief 带重试的mutex获取（确保硬件状态与软件状态一致）
 * @return true 获取成功
 */
static inline bool output_mutex_take_with_retry(void)
{
    if (!output_mutex) return false;
    // 重试3次，每次50ms，总计最多150ms
    for (int i = 0; i < 3; i++) {
        if (xSemaphoreTake(output_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            return true;
        }
    }
    return false;
}

esp_err_t gpio_driver_set_inlet_valve(bool state)
{
    if (state && output_state.emergency_active) {
        ESP_LOGW(TAG, "进水阀开启被拒绝：紧急停止激活中");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t trigger = safe_get_trigger_level();
    int level = calc_output_level_with_trigger(state, trigger);
    esp_err_t ret = gpio_set_level(GPIO_INLET_VALVE, level);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "进水阀GPIO写入失败: %s (期望=%d)", esp_err_to_name(ret), level);
    } else {
        // GPIO设置成功后必须更新状态（保持硬件与内存一致），重试确保成功
        if (output_mutex_take_with_retry()) {
            output_state.inlet_valve = state;
            xSemaphoreGive(output_mutex);
        } else {
            ESP_LOGE(TAG, "进水阀mutex获取失败(重试3次)，硬件与软件状态可能不一致");
        }
        ESP_LOGD(TAG, "进水阀: %s (GPIO=%d)", state ? "开启" : "关闭", level);
    }
    return ret;
}

esp_err_t gpio_driver_set_waste_valve(bool state)
{
    if (state && output_state.emergency_active) {
        ESP_LOGW(TAG, "废水阀开启被拒绝：紧急停止激活中");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t trigger = safe_get_trigger_level();
    int level = calc_output_level_with_trigger(state, trigger);
    esp_err_t ret = gpio_set_level(GPIO_WASTE_VALVE, level);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "废水阀GPIO写入失败: %s (期望=%d)", esp_err_to_name(ret), level);
    } else {
        if (output_mutex_take_with_retry()) {
            output_state.waste_valve = state;
            xSemaphoreGive(output_mutex);
        } else {
            ESP_LOGE(TAG, "废水阀mutex获取失败(重试3次)，硬件与软件状态可能不一致");
        }
        ESP_LOGD(TAG, "废水阀: %s (GPIO=%d)", state ? "开启" : "关闭", level);
    }
    return ret;
}

esp_err_t gpio_driver_set_return_valve(bool state)
{
    if (state && output_state.emergency_active) {
        ESP_LOGW(TAG, "回水阀开启被拒绝：紧急停止激活中");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t trigger = safe_get_trigger_level();
    int level = calc_output_level_with_trigger(state, trigger);
    esp_err_t ret = gpio_set_level(GPIO_RETURN_VALVE, level);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "回水阀GPIO写入失败: %s (期望=%d)", esp_err_to_name(ret), level);
    } else {
        if (output_mutex_take_with_retry()) {
            output_state.return_valve = state;
            xSemaphoreGive(output_mutex);
        } else {
            ESP_LOGE(TAG, "回水阀mutex获取失败(重试3次)，硬件与软件状态可能不一致");
        }
        ESP_LOGD(TAG, "回水阀: %s (GPIO=%d)", state ? "开启" : "关闭", level);
    }
    return ret;
}

esp_err_t gpio_driver_set_boost_pump(bool state)
{
    if (state && output_state.emergency_active) {
        ESP_LOGW(TAG, "增压泵开启被拒绝：紧急停止激活中");
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t trigger = safe_get_trigger_level();
    int level = calc_output_level_with_trigger(state, trigger);
    esp_err_t ret = gpio_set_level(GPIO_BOOST_PUMP, level);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "增压泵GPIO写入失败: %s (期望=%d)", esp_err_to_name(ret), level);
    } else {
        if (output_mutex_take_with_retry()) {
            output_state.boost_pump = state;
            xSemaphoreGive(output_mutex);
        } else {
            ESP_LOGE(TAG, "增压泵mutex获取失败(重试3次)，硬件与软件状态可能不一致");
        }
        ESP_LOGD(TAG, "增压泵: %s (GPIO=%d)", state ? "开启" : "关闭", level);
    }
    return ret;
}

esp_err_t gpio_driver_emergency_stop(void)
{
    ESP_LOGW(TAG, "紧急停止！关闭所有输出设备并锁定");

    uint8_t trigger = safe_get_trigger_level();
    int inactive_level = calc_output_level_with_trigger(false, trigger);

    /* 先设置GPIO（硬件优先），确保紧急响应速度 */
    gpio_set_level(GPIO_INLET_VALVE, inactive_level);
    gpio_set_level(GPIO_WASTE_VALVE, inactive_level);
    gpio_set_level(GPIO_RETURN_VALVE, inactive_level);
    gpio_set_level(GPIO_BOOST_PUMP, inactive_level);

    /* 使用重试机制更新软件状态，确保与硬件一致 */
    if (output_mutex && output_mutex_take_with_retry()) {
        output_state.inlet_valve = false;
        output_state.waste_valve = false;
        output_state.return_valve = false;
        output_state.boost_pump = false;
        output_state.emergency_active = true;  // 锁定：阻止后续set_*开启输出
        xSemaphoreGive(output_mutex);
    } else {
        /* 最终降级：直接写（硬件已关闭，软件状态短暂不一致） */
        output_state.inlet_valve = false;
        output_state.waste_valve = false;
        output_state.return_valve = false;
        output_state.boost_pump = false;
        output_state.emergency_active = true;
        ESP_LOGE(TAG, "emergency_stop: mutex重试失败，软件状态已直接更新");
    }

    return ESP_OK;
}

esp_err_t gpio_driver_clear_emergency(void)
{
    if (!output_state.emergency_active) {
        return ESP_OK;  // 未在紧急状态，无需操作
    }

    if (output_mutex && output_mutex_take_with_retry()) {
        output_state.emergency_active = false;
        xSemaphoreGive(output_mutex);
        ESP_LOGI(TAG, "紧急停止已解除，允许正常操作");
    } else {
        output_state.emergency_active = false;  // 降级：直接清除
        ESP_LOGW(TAG, "紧急停止已解除（降级模式）");
    }
    return ESP_OK;
}

// ==================== LED控制函数 ====================

esp_err_t gpio_driver_set_led1(bool state)
{
    esp_err_t ret = gpio_set_level(GPIO_LED_STATUS_1, state ? 1 : 0);
    if (ret == ESP_OK) {
        // LED状态更新使用mutex保护，避免竞态
        if (output_mutex && xSemaphoreTake(output_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            output_state.led1 = state;
            xSemaphoreGive(output_mutex);
        } else {
            // 降级处理：LED状态非关键，直接更新
            // ESP32-C3单核：bool赋值无并发写入风险，降级安全
            output_state.led1 = state;
        }
    }
    return ret;
}

esp_err_t gpio_driver_set_led2(bool state)
{
    esp_err_t ret = gpio_set_level(GPIO_LED_STATUS_2, state ? 1 : 0);
    if (ret == ESP_OK) {
        // LED状态更新使用mutex保护，避免竞态
        if (output_mutex && xSemaphoreTake(output_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            output_state.led2 = state;
            xSemaphoreGive(output_mutex);
        } else {
            // 降级处理：LED状态非关键，直接更新
            // ESP32-C3单核：bool赋值无并发写入风险，降级安全
            output_state.led2 = state;
        }
    }
    return ret;
}

// ==================== 状态查询函数 ====================

esp_err_t gpio_driver_get_output_states(bool *inlet_valve, bool *waste_valve,
                                         bool *return_valve, bool *boost_pump)
{
    if (output_mutex && xSemaphoreTake(output_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
        if (inlet_valve) *inlet_valve = output_state.inlet_valve;
        if (waste_valve) *waste_valve = output_state.waste_valve;
        if (return_valve) *return_valve = output_state.return_valve;
        if (boost_pump) *boost_pump = output_state.boost_pump;
        xSemaphoreGive(output_mutex);
        return ESP_OK;
    }
    // 降级：无锁读取（可能不一致）
    if (inlet_valve) *inlet_valve = output_state.inlet_valve;
    if (waste_valve) *waste_valve = output_state.waste_valve;
    if (return_valve) *return_valve = output_state.return_valve;
    if (boost_pump) *boost_pump = output_state.boost_pump;
    return ESP_ERR_TIMEOUT;
}

