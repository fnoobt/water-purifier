/**
 * @file main.c
 * @brief 净水器主控板程序 - 主入口
 * @note 基于ESP32-C3开发板，75G RO膜 + 3G压力桶
 */

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_chip_info.h"  // 芯片信息
#include "esp_wifi.h"
#include "esp_task_wdt.h"  // 任务看门狗
#include "nvs_flash.h"     // NVS用量诊断

// 模块头文件
#include "gpio_driver.h"
#include "tds_sensor.h"
#include "filter_manager.h"
#include "water_purifier_fsm.h"
#include "wifi_manager.h"
#include "web_server.h"
#include "config_manager.h"
#include "history_logger.h"
#include "ota_update.h"
#include "pm_manager.h"
#include "app_mqtt_public.h"

static const char *TAG = "MAIN";

/**
 * @brief 关键初始化失败时的安全停机
 * @note 尽力关闭全部继电器输出后保持循环，不启动自动控制。
 *       此时设备不会制水，但也不会因错误配置驱动泵阀。
 */
static void fatal_safe(const char *reason)
{
    ESP_LOGE(TAG, "严重初始化失败: %s，系统保持安全停机（需复位）", reason);
    gpio_driver_set_inlet_valve(false);
    gpio_driver_set_waste_valve(false);
    gpio_driver_set_return_valve(false);
    gpio_driver_set_boost_pump(false);
    gpio_driver_set_led1(false);
    gpio_driver_set_led2(false);
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

// ==================== 回调函数 ====================

static void fsm_state_callback(fsm_state_t old_state, fsm_state_t new_state)
{
    // 根据状态切换CPU频率
    if (new_state == FSM_STATE_PRODUCTION ||
        new_state == FSM_STATE_NORMAL_FLUSH ||
        new_state == FSM_STATE_PURE_FLUSH ||
        new_state == FSM_STATE_TANK_FULL) {
        // 制水和冲洗期间保持160MHz高性能
        pm_manager_set_cpu_mode(false);
    } else {
        // 待机/缺水/停止/漏水时降低到80MHz
        pm_manager_set_cpu_mode(true);
    }

    // 纯水洗膜期间跳过TDS报警检测（泵停止、进水阀关闭，TDS读数无效）
    if (new_state == FSM_STATE_PURE_FLUSH) {
        tds_sensor_set_skip_alarm_detection(true);
    } else if (old_state == FSM_STATE_PURE_FLUSH) {
        tds_sensor_set_skip_alarm_detection(false);
        // 泵停机后TDS传感器需要稳定时间（电极表面水层瞬变导致短暂读数异常）
        // 设置5秒定时跳过窗口，防止瞬态读数触发误报
        tds_sensor_skip_alarm_for_ms(5000);
    }

    // 发布MQTT状态更新
    if (mqtt_client_is_connected()) {
        mqtt_publish_purifier_status();
    }
}

static void wifi_state_callback(wifi_state_t state)
{
    ESP_LOGI(TAG, "WiFi状态: %s", wifi_manager_get_state_name(state));

    if (state == WIFI_STATE_CONNECTED) {
        // WiFi连接成功后启动MQTT（IP已在wifi_manager中打印）
        system_config_t cfg;
        config_manager_get_config(&cfg);

        if (cfg.mqtt_enabled && strlen(cfg.mqtt_broker) > 0) {
            ESP_LOGI(TAG, "启动MQTT客户端...");

            mqtt_config_t mqtt_cfg = {0};
            strncpy(mqtt_cfg.broker_uri, cfg.mqtt_broker, sizeof(mqtt_cfg.broker_uri) - 1);

            uint8_t mac[6] = {0};
            esp_wifi_get_mac(WIFI_IF_STA, mac);
            snprintf(mqtt_cfg.client_id, sizeof(mqtt_cfg.client_id),
                     "water-purifier-%02X%02X%02X", mac[3], mac[4], mac[5]);

            strncpy(mqtt_cfg.username, cfg.mqtt_username, sizeof(mqtt_cfg.username) - 1);
            strncpy(mqtt_cfg.password, cfg.mqtt_password, sizeof(mqtt_cfg.password) - 1);
            strncpy(mqtt_cfg.topic_prefix, cfg.mqtt_topic_prefix, sizeof(mqtt_cfg.topic_prefix) - 1);
            mqtt_cfg.keepalive = 60;
            mqtt_cfg.qos = 0;
            mqtt_cfg.retain = false;

            mqtt_client_set_config(&mqtt_cfg);
            mqtt_client_start();
            // Home Assistant发现配置在MQTT_EVENT_CONNECTED事件中自动发送
        }
    } else if (state == WIFI_STATE_DISCONNECTED || state == WIFI_STATE_RECONNECTING) {
        // WiFi断开/重连时停止MQTT（避免无WiFi时MQTT重连浪费资源）
        if (mqtt_client_is_connected()) {
            ESP_LOGI(TAG, "WiFi断开，停止MQTT客户端...");
            mqtt_client_stop();
        }
    }
}

// ==================== NVS用量诊断 ====================

// NVS低空间告警阈值（可用条目数）：PHY校准数据(~2KB≈65条目)在此之前就已无法保存，
// 告警需预留余量让配置/统计保存还能继续工作
#define NVS_AVAIL_WARN_THRESHOLD    150
// 告警恢复滞回，防止边界抖动反复告警
#define NVS_AVAIL_WARN_HYSTERESIS   50

/**
 * @brief 检查NVS剩余空间，低于阈值时告警（边沿触发，恢复滞回后重新武装）
 * @note NVS写满时配置/统计保存会静默失败，提前告警避免事后才发现
 *       用量明细输出见 config_manager_log_nvs_usage()
 */
static void check_nvs_space(void)
{
    static bool nvs_low_warned = false;

    nvs_stats_t stats;
    if (nvs_get_stats(NULL, &stats) != ESP_OK) {
        return;
    }

    if (!nvs_low_warned && stats.available_entries < NVS_AVAIL_WARN_THRESHOLD) {
        nvs_low_warned = true;
        ESP_LOGW(TAG, "NVS空间不足! 可用条目%u/%u (阈值%u), 配置保存可能失败, "
                 "命名空间明细见启动日志",
                 (unsigned)stats.available_entries, (unsigned)stats.total_entries,
                 (unsigned)NVS_AVAIL_WARN_THRESHOLD);
    } else if (nvs_low_warned &&
               stats.available_entries >= NVS_AVAIL_WARN_THRESHOLD + NVS_AVAIL_WARN_HYSTERESIS) {
        nvs_low_warned = false;
        ESP_LOGI(TAG, "NVS空间恢复: 可用条目%u/%u",
                 (unsigned)stats.available_entries, (unsigned)stats.total_entries);
    }
}

// ==================== 监控任务 ====================

static void monitor_task(void *arg)
{
    ESP_LOGI(TAG, "监控任务启动");

    // 注册监控任务到看门狗（必须在循环reset前注册）
    esp_err_t wdt_ret = esp_task_wdt_add(NULL);
    if (wdt_ret == ESP_OK) {
        ESP_LOGI(TAG, "监控任务已注册到看门狗");
    } else {
        ESP_LOGW(TAG, "监控任务看门狗注册失败: %s", esp_err_to_name(wdt_ret));
    }

    uint32_t loop_count = 0;

    while (1) {
        // 重置看门狗（循环开始时）
        esp_task_wdt_reset();

        // 每30秒执行一次完整检查
        if (loop_count % 30 == 0) {
            // 漏水检测由FSM内部check_inputs()每100ms完成（含5秒确认防误报），无需monitor重复检测

            // 状态日志改为DEBUG级别，减少刷屏
            fsm_state_t state = fsm_get_state();
            tds_dual_measurement_t tds;
            tds_sensor_get_latest_dual(&tds);

            ESP_LOGD(TAG, "状态: %s, TDS: %.0f/%.0f ppm",
                     fsm_get_state_name(state),
                     tds.inlet.valid ? tds.inlet.tds_value : 0,
                     tds.outlet.valid ? tds.outlet.tds_value : 0);

            // 堆内存监控（仅异常时输出）
            pm_manager_check_heap();

            // WiFi TX功率动态调整（基于RSSI）
            if (wifi_manager_is_connected()) {
                int8_t rssi = wifi_manager_get_rssi();
                if (rssi != 0) {
                    pm_manager_adjust_wifi_tx_power(rssi);
                }
            }

            // 发布MQTT状态
            if (mqtt_client_is_connected()) {
                mqtt_publish_purifier_status();
                mqtt_publish_tds_value();
                // MQTT发布后重置看门狗
                esp_task_wdt_reset();
            }
        }

        // 每小时检查一次NVS剩余空间（低空间时边沿告警，偏移半小时错开启动统计）
        if (loop_count % 3600 == 1800) {
            check_nvs_space();
        }

        loop_count++;

        // 关键：延迟时间必须小于看门狗超时（5秒）
        // 使用1秒延迟确保每秒都能reset看门狗
        vTaskDelay(pdMS_TO_TICKS(1000));  // 1秒
    }
}

// ==================== 主函数 ====================

void app_main(void)
{
    // 生产环境日志级别设置（保留关键INFO日志，Web页面可按级别过滤）
    // 调试时可临时改为 ESP_LOG_DEBUG
    esp_log_level_set("CONFIG", ESP_LOG_INFO);
    esp_log_level_set("GPIO_DRIVER", ESP_LOG_INFO);
    esp_log_level_set("TDS", ESP_LOG_INFO);
    esp_log_level_set("FILTER_MGR", ESP_LOG_INFO);
    esp_log_level_set("FSM", ESP_LOG_INFO);
    esp_log_level_set("HISTORY", ESP_LOG_INFO);
    esp_log_level_set("WIFI", ESP_LOG_INFO);
    esp_log_level_set("WEB", ESP_LOG_INFO);
    esp_log_level_set("APP_MQTT", ESP_LOG_INFO);
    esp_log_level_set("OTA", ESP_LOG_INFO);
    esp_log_level_set("PM", ESP_LOG_INFO);
    esp_log_level_set("MAIN", ESP_LOG_INFO);

    // 提前启动日志拦截器，捕获所有初始化日志
    web_server_init_log_interceptor();

    // 获取芯片信息
    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);
    const char *chip_model;
    switch (chip_info.model) {
        case CHIP_ESP32:    chip_model = "ESP32"; break;
        case CHIP_ESP32C2:  chip_model = "ESP32-C2"; break;
        case CHIP_ESP32C3:  chip_model = "ESP32-C3"; break;
        case CHIP_ESP32C6:  chip_model = "ESP32-C6"; break;
        case CHIP_ESP32H2:  chip_model = "ESP32-H2"; break;
        case CHIP_ESP32P4:  chip_model = "ESP32-P4"; break;
        case CHIP_ESP32S2:  chip_model = "ESP32-S2"; break;
        case CHIP_ESP32S3:  chip_model = "ESP32-S3"; break;
        default:            chip_model = "未知"; break;
    }

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  净水器主控板程序启动");
    ESP_LOGI(TAG, "  硬件: %s (%d核)", chip_model, chip_info.cores);
    ESP_LOGI(TAG, "========================================");

    // 0. 任务看门狗说明
    // ESP-IDF v6.0系统启动时已初始化看门狗（~5秒超时），无需重复初始化
    // 我们的monitor和fsm任务会注册到看门狗并定期reset
    ESP_LOGI(TAG, "[0/10] 任务看门狗由系统配置（~5秒超时）");

    // 1. 初始化配置管理器
    ESP_LOGI(TAG, "[1/10] 初始化配置管理器...");
    if (config_manager_init() != ESP_OK) {
        fatal_safe("配置管理器初始化失败");
    }
    config_manager_print_config();

    // 读取当前配置（尤其继电器触发电平必须在输出初始化前生效）
    system_config_t cfg;
    if (config_manager_get_config(&cfg) != ESP_OK) {
        fatal_safe("读取系统配置失败");
    }

    // 2. 初始化GPIO（先写安全电平再启用输出，防止高触发继电器上电误动作）
    ESP_LOGI(TAG, "[2/10] 初始化GPIO驱动...");
    if (gpio_driver_init_inputs() != ESP_OK) {
        fatal_safe("GPIO输入初始化失败");
    }
    if (gpio_driver_init_outputs(cfg.relay_trigger_level) != ESP_OK) {
        fatal_safe("GPIO输出初始化失败");
    }
    if (gpio_driver_init_leds() != ESP_OK) {
        ESP_LOGW(TAG, "LED初始化失败，继续运行");
    }

    // 3. 初始化电源管理（FSM回调会调用pm_manager_set_cpu_mode，需提前初始化）
    ESP_LOGI(TAG, "[3/10] 初始化电源管理...");
    if (pm_manager_init() != ESP_OK) {
        ESP_LOGW(TAG, "电源管理初始化失败");
    }

    // 4. 初始化TDS传感器
    ESP_LOGI(TAG, "[4/10] 初始化TDS传感器...");
    tds_sensor_init();
    tds_sensor_set_alarm_threshold(TDS_SENSOR_INLET, cfg.tds_inlet_threshold);
    tds_sensor_set_alarm_threshold(TDS_SENSOR_OUTLET, cfg.tds_outlet_threshold);
    // 加载TDS校准参数（从config_manager持久化数据恢复）
    tds_calibration_t cal;
    cal.offset = cfg.tds_calibration_offset[TDS_SENSOR_INLET];
    cal.scale = cfg.tds_calibration_scale[TDS_SENSOR_INLET];
    tds_sensor_set_calibration(TDS_SENSOR_INLET, &cal);
    cal.offset = cfg.tds_calibration_offset[TDS_SENSOR_OUTLET];
    cal.scale = cfg.tds_calibration_scale[TDS_SENSOR_OUTLET];
    tds_sensor_set_calibration(TDS_SENSOR_OUTLET, &cal);
    filter_mgr_init();
    tds_sensor_start();

    // 5. 初始化状态机
    ESP_LOGI(TAG, "[5/10] 初始化状态机...");
    if (fsm_init() != ESP_OK) {
        fatal_safe("状态机初始化失败");
    }
    fsm_register_state_callback(fsm_state_callback);
    fsm_set_normal_flush_duration(cfg.normal_flush_duration_sec);
    fsm_set_pure_flush_duration(cfg.pure_flush_duration_sec);
    fsm_set_filter_flush_duration(cfg.filter_flush_duration_sec);
    fsm_set_production_timeout(cfg.production_timeout_sec);
    fsm_set_leak_confirm_time(cfg.leak_confirm_time_sec);
    fsm_set_tank_confirm_time(cfg.tank_confirm_time_sec);
    fsm_set_water_hammer_delays(cfg.water_hammer_valve_open_delay_ms,
                                 cfg.water_hammer_pump_stop_delay_ms,
                                 cfg.water_hammer_valve_close_delay_ms);
    fsm_set_runtime_save_interval(cfg.runtime_save_interval_min);
    fsm_set_production_rate_by_membrane(cfg.ro_membrane_type);

    // 6. 初始化历史记录模块（先于FSM启动，避免启动早期业务事件丢失）
    ESP_LOGI(TAG, "[6/10] 初始化历史记录模块...");
    history_logger_init();

    if (fsm_start() != ESP_OK) {
        fatal_safe("状态机启动失败");
    }

    // 7. 初始化WiFi
    ESP_LOGI(TAG, "[7/10] 初始化WiFi...");
    wifi_manager_init();
    wifi_manager_register_callback(wifi_state_callback);
    wifi_manager_start();

    // 8. 初始化MQTT客户端
    ESP_LOGI(TAG, "[8/10] 初始化MQTT客户端...");
    mqtt_client_init();

    // 9. 初始化OTA模块
    ESP_LOGI(TAG, "[9/10] 初始化OTA模块...");
    if (ota_update_init() != ESP_OK) {
        ESP_LOGW(TAG, "OTA模块初始化失败，固件升级功能不可用");
    }

    // 10. 初始化Web服务器
    ESP_LOGI(TAG, "[10/10] 初始化Web服务器...");
    web_server_init();
    web_server_start();

    // NVS用量诊断：输出分区统计+按命名空间键数/条目估算明细
    // （此时WiFi/PHY校准数据的写入已尝试，统计反映真实占用状态）
    config_manager_log_nvs_usage();

    // 创建监控任务（高优先级，确保能及时reset看门狗）
    // 优先级必须高于fsm_task(5)，否则会被阻塞导致看门狗超时
    BaseType_t ret = xTaskCreate(monitor_task, "monitor", 2048, NULL, 6, NULL);
    if (ret != pdPASS) {
        ESP_LOGE(TAG, "监控任务创建失败");
    }

    ESP_LOGI(TAG, "========================================");
    ESP_LOGI(TAG, "  系统初始化完成！可用内存: %lu bytes", esp_get_free_heap_size());
    ESP_LOGI(TAG, "========================================");
    // 主循环
    while (1) {
        vTaskDelay(pdMS_TO_TICKS(60000));  // 1分钟
    }
}