/*
 * RsLog.c — 便携追加式文本日志实现。纯 C11；localtime 按平台分支：
 * _WIN32 用 localtime_s，其余用 localtime_r。
 */

#include "RsLog.h"

#include <time.h>

int rs_log_open(RS_LOG *log, const char *path)
{
    if (log == NULL || path == NULL) {
        return 0;
    }
    log->fp = fopen(path, "a");
    if (log->fp == NULL) {
        return 0;
    }
    return 1;
}

void rs_log_close(RS_LOG *log)
{
    if (log == NULL || log->fp == NULL) {
        return;
    }
    fclose(log->fp);
    log->fp = NULL;
}

int rs_log_write(RS_LOG *log, const char *line)
{
    time_t now;
    struct tm tmv;
    struct tm *tmp;
    char stamp[32];

    if (log == NULL || log->fp == NULL || line == NULL) {
        return 0;
    }

    now = time(NULL);
#ifdef _WIN32
    if (localtime_s(&tmv, &now) != 0) {
        return 0;
    }
    tmp = &tmv;
#else
    tmp = localtime_r(&now, &tmv);
    if (tmp == NULL) {
        return 0;
    }
#endif

    if (strftime(stamp, sizeof(stamp), "[%Y-%m-%dT%H:%M:%S] ", tmp) == 0) {
        return 0;
    }
    if (fputs(stamp, log->fp) == EOF) {
        return 0;
    }
    if (fputs(line, log->fp) == EOF) {
        return 0;
    }
    if (fputc('\n', log->fp) == EOF) {
        return 0;
    }
    if (fflush(log->fp) != 0) {
        return 0;
    }
    return 1;
}

int rs_log_is_open(const RS_LOG *log)
{
    return log != NULL && log->fp != NULL;
}
