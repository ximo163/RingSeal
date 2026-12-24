/*
 * main.c — RingSealSvc.exe 最小可编译桩（C11，SCM 服务）。
 * 当前阶段（issue #1）只打印版本即返回；SCM 注册、驱动通信口、
 * 弹框分发、规则持久化同步、剪贴板管控、UI 管道是后续功能单。
 *
 * 便携核心 RsRules/RsLog 编入本工程做 MSVC 侧编译验证。
 */

#include <stdio.h>

#include "RsProto.h"
#include "RsRules.h"
#include "RsLog.h"

#define RS_SVC_VERSION "0.1.0-skeleton"

int main(void)
{
    /* 引用契约/便携核心符号，验证编入的 .c 真实链接进二进制。 */
    RS_RULE_TABLE table;
    RS_LOG log;

    rs_rules_init(&table);
    log.fp = NULL;

    printf("RingSealSvc %s (rules=%u/%u, log_open=%d)\n",
           RS_SVC_VERSION,
           (unsigned int)table.count,
           (unsigned int)RS_RULE_MAX,
           rs_log_is_open(&log));
    return 0;
}
