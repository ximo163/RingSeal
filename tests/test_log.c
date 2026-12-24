/*
 * test_log.c — 日志锁：落盘（时间戳前缀）、追加续写、关闭后写不崩。
 * 临时文件用 PID 后缀命名避免叠加。
 */

#include "RsLog.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

#ifdef _WIN32
#include <process.h>
#define rs_getpid _getpid
#else
#include <unistd.h>
#define rs_getpid getpid
#endif

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            failures++;                                                 \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);     \
        }                                                               \
    } while (0)

static void read_all(const char *path, char *buf, size_t cap)
{
    FILE *fp = fopen(path, "r");
    size_t n = 0;
    int c;
    if (fp == NULL) {
        buf[0] = '\0';
        return;
    }
    while ((c = fgetc(fp)) != EOF && n + 1 < cap) {
        buf[n++] = (char)c;
    }
    buf[n] = '\0';
    fclose(fp);
}

int main(void)
{
    char path[64];
    char content[4096];
    RS_LOG log;
    RS_LOG closed;
    int lines_before = 0;
    int lines_after = 0;
    size_t i;

    snprintf(path, sizeof(path), "test_log_tmp_%ld.log", (long)rs_getpid());

    /* 1. 落盘：写两行，逐行带 [YYYY-MM-DDTHH:MM:SS] 前缀 */
    CHECK(rs_log_open(&log, path));
    CHECK(rs_log_is_open(&log));
    CHECK(rs_log_write(&log, "first line"));
    CHECK(rs_log_write(&log, "second line"));
    rs_log_close(&log);
    CHECK(!rs_log_is_open(&log));

    read_all(path, content, sizeof(content));
    /* 时间戳形状：行首 [ 开头，ISO 形态字符在位 */
    CHECK(content[0] == '[');
    CHECK(content[5] == '-' && content[8] == '-');
    CHECK(content[11] == 'T');
    CHECK(strstr(content, "] first line\n") != NULL);
    CHECK(strstr(content, "] second line\n") != NULL);
    /* 两行各一个时间戳 */
    for (i = 0; content[i] != '\0'; i++) {
        if (content[i] == '[') {
            lines_before++;
        }
    }
    CHECK(lines_before == 2);

    /* 2. 续写：重新打开追加，旧内容不丢 */
    CHECK(rs_log_open(&log, path));
    CHECK(rs_log_write(&log, "third line"));
    rs_log_close(&log);

    read_all(path, content, sizeof(content));
    CHECK(strstr(content, "first line") != NULL);
    CHECK(strstr(content, "second line") != NULL);
    CHECK(strstr(content, "] third line\n") != NULL);
    for (i = 0; content[i] != '\0'; i++) {
        if (content[i] == '[') {
            lines_after++;
        }
    }
    CHECK(lines_after == 3);

    /* 3. 关闭后写：不崩、返回 0、文件不变 */
    CHECK(!rs_log_write(&log, "must not appear"));
    closed.fp = NULL;
    CHECK(!rs_log_write(&closed, "nor this"));
    rs_log_close(&closed); /* 对未打开的日志 close 安全 */

    read_all(path, content, sizeof(content));
    CHECK(strstr(content, "must not appear") == NULL);
    CHECK(strstr(content, "nor this") == NULL);

    /* 4. 时间戳确实接近当前时间（年份合理，防格式串错位） */
    {
        time_t now = time(NULL);
        struct tm *tmv = localtime(&now);
        int year = (content[1] - '0') * 1000 + (content[2] - '0') * 100 +
                   (content[3] - '0') * 10 + (content[4] - '0');
        CHECK(year == tmv->tm_year + 1900);
    }

    /* 本仓不做删除动作：临时文件留在原地由系统清理策略处理；
     * PID 后缀保证重跑互不叠加。 */

    if (failures != 0) {
        printf("test_log: %d failure(s)\n", failures);
        return 1;
    }
    printf("test_log: OK\n");
    return 0;
}
