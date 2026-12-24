/*
 * RsLog.h — 便携追加式文本日志。
 *
 * 行前缀 [YYYY-MM-DDTHH:MM:SS]（本地时间），即时 flush；接口
 * open/close/write/is_open。localtime 按平台分支：_WIN32 用 localtime_s，
 * 其余用 localtime_r。
 */

#ifndef RS_LOG_H
#define RS_LOG_H

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct RS_LOG {
    FILE *fp;
} RS_LOG;

/* 以追加模式打开（不存在则创建）；失败返回 0，成功返回 1。 */
int rs_log_open(RS_LOG *log, const char *path);

/* 关闭并清零句柄；对已关闭/未打开的日志调用安全（空操作）。 */
void rs_log_close(RS_LOG *log);

/* 写一行：自动加 [时间戳] 前缀与 \n 结尾，写完立即 flush。
 * 未打开/已关闭时调用安全返回 0 不崩溃；成功返回 1。 */
int rs_log_write(RS_LOG *log, const char *line);

int rs_log_is_open(const RS_LOG *log);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_LOG_H */
