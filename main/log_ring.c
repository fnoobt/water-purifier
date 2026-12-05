/**
 * @file log_ring.c
 * @brief 日志环形缓冲、vprintf钩子与一致快照实现
 */

#include "log_ring.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "portmacro.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// 输出行缓冲：IDF日志在截断前最多保留255字节，附加换行
#define LOG_HOOK_BUF_SIZE 256

static char s_log_buf[LOG_RING_SIZE];
static volatile uint32_t s_log_head = 0;
static volatile uint32_t s_log_tail = 0;
static volatile uint32_t s_log_generation = 0;
static portMUX_TYPE s_log_lock = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_original_vprintf = NULL;

static void log_buf_write(const char *data, size_t len)
{
    if (len == 0) return;

    taskENTER_CRITICAL(&s_log_lock);
    for (size_t i = 0; i < len; i++) {
        s_log_buf[s_log_head] = data[i];
        s_log_head = (s_log_head + 1) % LOG_RING_SIZE;
        if (s_log_head == s_log_tail) {
            s_log_tail = (s_log_tail + 1) % LOG_RING_SIZE;
            s_log_generation++;
        }
    }
    taskEXIT_CRITICAL(&s_log_lock);
}

static int log_vprintf_hook(const char *fmt, va_list args)
{
    char buf[LOG_HOOK_BUF_SIZE];

    // va_list只能被消费一次：格式化使用副本，原始args留给串口输出
    va_list args_copy;
    va_copy(args_copy, args);
    int len = vsnprintf(buf, sizeof(buf), fmt, args_copy);
    va_end(args_copy);

    if (len > 0) {
        if (len >= (int)sizeof(buf)) {
            // 截断时覆盖最后一个字符为换行，防止下一条日志粘在本行尾部
            buf[sizeof(buf) - 2] = '\n';
            len = (int)sizeof(buf) - 1;
        }
        log_buf_write(buf, (size_t)len);
    }

    if (s_original_vprintf) {
        return s_original_vprintf(fmt, args);
    }
    return 0;
}

int log_ring_start_interceptor(void)
{
    if (s_original_vprintf != NULL) {
        return 0;  // 已初始化
    }
    s_original_vprintf = esp_log_set_vprintf(log_vprintf_hook);
    return 0;
}

int log_ring_snapshot(char *dst, size_t dst_size, size_t *out_len, uint32_t *out_generation)
{
    if (!dst || !out_len || dst_size < LOG_RING_SIZE) {
        return -1;
    }

    taskENTER_CRITICAL(&s_log_lock);
    uint32_t head = s_log_head;
    uint32_t tail = s_log_tail;
    size_t used = (head >= tail) ? (size_t)(head - tail)
                                : (size_t)(LOG_RING_SIZE - tail + head);
    if (head >= tail) {
        if (used) memcpy(dst, s_log_buf + tail, used);
    } else {
        size_t first = (size_t)(LOG_RING_SIZE - tail);
        memcpy(dst, s_log_buf + tail, first);
        if (head) memcpy(dst + first, s_log_buf, head);
    }
    if (out_generation) *out_generation = s_log_generation;
    taskEXIT_CRITICAL(&s_log_lock);

    *out_len = used;
    return 0;
}

void log_ring_parse_line(const char *line, size_t len, char *level_out,
                         uint32_t *boot_ms_out, size_t *content_offset_out)
{
    char level = 0;
    uint32_t boot_ms = 0;
    size_t content = 0;

    if (line && len >= 5 &&
        (line[0] == 'E' || line[0] == 'W' || line[0] == 'I' || line[0] == 'D') &&
        line[1] == ' ' && line[2] == '(') {
        size_t close = 3;
        while (close < len && line[close] != ')') close++;
        if (close < len && line[close] == ')') {
            char ts[24];
            size_t ts_len = close - 3;
            if (ts_len > 0 && ts_len < sizeof(ts)) {
                memcpy(ts, line + 3, ts_len);
                ts[ts_len] = '\0';
                boot_ms = (uint32_t)strtoll(ts, NULL, 10);
                level = line[0];
                content = close + 1;
                if (content < len && line[content] == ' ') content++;
            }
        }
    }

    if (level_out) *level_out = level;
    if (boot_ms_out) *boot_ms_out = boot_ms;
    if (content_offset_out) *content_offset_out = content;
}

size_t log_ring_format_html_line(char *dst, size_t dst_size, const char *line, size_t len,
                                 bool has_wall_time, time_t now_wall, uint32_t now_log_ms)
{
    if (!dst || dst_size < 16) return 0;

    char level = 0;
    uint32_t boot_ms = 0;
    size_t content = 0;
    log_ring_parse_line(line, len, &level, &boot_ms, &content);

    // 为尾部标签/换行/NUL预留空间，保证任何分支都不越界
    const size_t tail_reserve = (level ? 8 : 1) + 4;  // +4允许截断省略号
    size_t pos = 0;
    bool truncated = false;

    #define APPEND_STR(s) do { \
        size_t n_ = strlen(s); \
        if (pos + n_ + tail_reserve < dst_size) { \
            memcpy(dst + pos, s, n_); \
            pos += n_; \
        } else { \
            truncated = true; \
        } \
    } while (0)

    if (level) {
        char span[20];
        snprintf(span, sizeof(span), "<span class='%c'>", level);
        APPEND_STR(span);
    }

    (void)now_wall;
    (void)now_log_ms;

    if (level && has_wall_time && boot_ms > 0) {
#ifndef LOG_RING_NO_WALL_TIME
        uint32_t age_ms = now_log_ms - boot_ms;  // uint32回绕减法，49.7天后仍正确
        time_t log_time = now_wall - (time_t)(age_ms / 1000);
        struct tm tm_log;
        localtime_r(&log_time, &tm_log);
        char ts[48];
        snprintf(ts, sizeof(ts), "[%04d-%02d-%02d %02d:%02d:%02d] ",
                 tm_log.tm_year + 1900, tm_log.tm_mon + 1, tm_log.tm_mday,
                 tm_log.tm_hour, tm_log.tm_min, tm_log.tm_sec);
        APPEND_STR(ts);
#endif
    }

    if (level) {
        char prefix[3] = { level, ' ', '\0' };
        APPEND_STR(prefix);
    }

    if (content >= len) content = len;

    for (size_t i = content; i < len; i++) {
        char ch = line[i];
        const char *esc = NULL;
        if (ch == '<') esc = "&lt;";
        else if (ch == '>') esc = "&gt;";
        else if (ch == '&') esc = "&amp;";

        size_t need = esc ? strlen(esc) : 1;
        if (pos + need + tail_reserve >= dst_size) {
            truncated = true;
            break;
        }
        if (esc) {
            memcpy(dst + pos, esc, need);
            pos += need;
        } else {
            dst[pos++] = ch;
        }
    }

    if (truncated) {
        const char *ellipsis = "...";
        if (pos + 3 + tail_reserve < dst_size) {
            memcpy(dst + pos, ellipsis, 3);
            pos += 3;
        }
    }

    if (level) {
        if (pos + 8 + 1 <= dst_size) {
            memcpy(dst + pos, "</span>\n", 8);
            pos += 8;
        } else {
            // 理论上不会到达；保证至少换行+NUL
            dst[pos < dst_size - 1 ? pos : dst_size - 2] = '\n';
            pos = dst_size - 1;
        }
    } else {
        if (pos + 1 + 1 <= dst_size) {
            dst[pos++] = '\n';
        }
    }

    dst[pos < dst_size ? pos : dst_size - 1] = '\0';
    return pos;

    #undef APPEND_STR
}

int log_ring_collect_line_starts(const char *data, size_t len, size_t *starts, int max_lines)
{
    if (!data || !starts || max_lines <= 0) return 0;

    int count = 0;
    size_t end = len;
    while (end > 0 && count < max_lines) {
        while (end > 0 && (data[end - 1] == '\n' || data[end - 1] == '\r')) end--;
        if (end == 0) break;

        size_t start = end;
        while (start > 0 && data[start - 1] != '\n' && data[start - 1] != '\r') start--;
        starts[count++] = start;
        end = start;
    }
    return count;
}
