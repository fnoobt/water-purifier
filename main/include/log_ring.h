/**
 * @file log_ring.h
 * @brief 8KB日志环形缓冲、日志钩子与一致快照接口
 * @note 写入器为任意任务（esp_log vprintf钩子）；读取器（Web）只使用快照，
 *       不在锁外直接访问共享ring。格式化函数为纯函数，便于主机侧测试。
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <time.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LOG_RING_SIZE 8192
#define LOG_LINE_MAX 300

/**
 * @brief 启动日志拦截器（在系统初始化最开始调用）
 * @return ESP_OK 成功
 */
int log_ring_start_interceptor(void);

/**
 * @brief 将ring内容线性复制到调用方缓冲区
 * @param dst 目标缓冲区，至少LOG_RING_SIZE字节
 * @param dst_size 目标大小
 * @param out_len 输出：线性化后的字节数（从旧到新）
 * @param out_generation 输出：覆盖代数
 * @return 0成功，-1参数错误或缓冲区不足
 * @note 复制在同一个临界区内完成，返回的是某一时刻的一致快照。
 */
int log_ring_snapshot(char *dst, size_t dst_size, size_t *out_len, uint32_t *out_generation);

/**
 * @brief 解析单行IDF日志的级别、启动毫秒时间戳和内容起点
 * @param line 行内容（不含换行）
 * @param len 行长度
 * @param level_out 输出：E/W/I/D，无法识别时为0
 * @param boot_ms_out 输出：括号内毫秒时间戳，无法识别时为0
 * @param content_offset_out 输出：日志正文起始偏移
 * @return 无
 */
void log_ring_parse_line(const char *line, size_t len, char *level_out,
                         uint32_t *boot_ms_out, size_t *content_offset_out);

/**
 * @brief 将一行日志格式化为带时间戳/级别/HTML转义的有界文本
 * @param dst 输出缓冲区
 * @param dst_size 输出容量
 * @param line 原始行
 * @param len 原始行长度
 * @param has_wall_time true=墙钟已同步
 * @param now_wall 当前墙钟
 * @param now_log_ms 当前日志毫秒时钟
 * @return 实际输出长度（不含结尾NUL）；0表示无法输出
 * @note 输出始终以'\n'结尾并NUL终止；任何情况下不越界，超长内容安全截断。
 */
size_t log_ring_format_html_line(char *dst, size_t dst_size, const char *line, size_t len,
                                 bool has_wall_time, time_t now_wall, uint32_t now_log_ms);

/**
 * @brief 从线性快照中提取最后一组行的起始偏移（最多max_lines条，按旧到新）
 * @param data 线性快照
 * @param len 快照长度
 * @param starts 输出起始偏移数组
 * @param max_lines 数组容量
 * @return 实际行数
 */
int log_ring_collect_line_starts(const char *data, size_t len, size_t *starts, int max_lines);

#ifdef __cplusplus
}
#endif
