#include "log_ring.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static void test_parse_line(void)
{
    char level;
    uint32_t boot_ms;
    size_t content;

    const char *a = "I (2766429000) TAG: hello";
    log_ring_parse_line(a, strlen(a), &level, &boot_ms, &content);
    assert(level == 'I');
    assert(boot_ms == 2766429000u);
    assert(content == 15);  // "TAG: hello" 起点
    assert(strcmp(a + content, "TAG: hello") == 0);

    // 预编译WiFi驱动用有符号%d打印同一uint32毫秒值
    const char *b = "W (-2107206213) wifi: msg";
    log_ring_parse_line(b, strlen(b), &level, &boot_ms, &content);
    assert(level == 'W');
    assert(boot_ms == (uint32_t)2187761083u);
    assert(strcmp(b + content, "wifi: msg") == 0);

    const char *c = "continuation line";
    log_ring_parse_line(c, strlen(c), &level, &boot_ms, &content);
    assert(level == 0);
    assert(boot_ms == 0);
    assert(content == 0);
}

static void test_format_bounded(void)
{
    // 构造接近环缓冲单行上限的内容，全部使用最坏HTML转义 '&'
    char line[LOG_LINE_MAX];
    const char *prefix = "I (100) TAG: ";
    size_t plen = strlen(prefix);
    memcpy(line, prefix, plen);
    size_t n = LOG_LINE_MAX - 1 - plen;
    for (size_t i = 0; i < n; i++) line[plen + i] = '&';
    size_t len = plen + n;

    char buf[1600];
    size_t out = log_ring_format_html_line(buf, sizeof(buf), line, len, false, 0, 0);
    assert(out > 0 && out < sizeof(buf));
    assert(buf[out] == '\0');
    assert(out >= 1 && buf[out - 1] == '\n');

    // 用较小的旧缓冲区测试边界：前后守卫字节不得被改写
    unsigned char guarded[420 + 16];
    memset(guarded, 0xA5, sizeof(guarded));
    size_t small_out = log_ring_format_html_line((char *)guarded + 8, 420,
                                                 line, len, false, 0, 0);
    assert(small_out > 0 && small_out < 420);
    for (int i = 0; i < 8; i++) assert(guarded[i] == 0xA5);
    for (size_t i = 8 + 420; i < sizeof(guarded); i++) assert(guarded[i] == 0xA5);
}

static void test_collect_starts(void)
{
    const char *data = "one\nsecond\nthird\n";
    size_t len = strlen(data);
    size_t starts[8];
    int count = log_ring_collect_line_starts(data, len, starts, 8);
    assert(count == 3);
    // 返回值按“最新在前”排列
    assert(starts[0] == 11);  // "third"
    assert(starts[1] == 4);   // "second"
    assert(starts[2] == 0);   // "one"

    int limited = log_ring_collect_line_starts(data, len, starts, 1);
    assert(limited == 1);
    assert(starts[0] == 11);
}

int main(void)
{
    test_parse_line();
    test_format_bounded();
    test_collect_starts();
    printf("host log_ring tests passed\n");
    return 0;
}
