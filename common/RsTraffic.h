/*
 * RsTraffic.h — 流量归账判定的公共纯函数面（issue #27）。
 *
 * 两侧共用（内核 driver/ 与用户态 service/ 同语义编译；tests/
 * test_traffic.c 是先红后绿的真值表锁）：
 *   - 内核 KTraffic.c 在 ALE 流建立 classify 里调它定归账桶；
 *   - 服务侧对同判定面做的任何复算走同一函数，语义不二义。
 *
 * 归账语义（R2/R3/R4 的全部判定面，输入三谓词、输出四桶）：
 *   SKIP        不计——代理进程的回环腿：真应用的客户端流已在应用
 *               侧计过，回环再计即双计（R1 回环双腿模型）；
 *   RELAY       独立 @relay 桶——代理重发的 WAN 流量：不摊给应用、
 *               也不隐藏（诚实原则）；
 *   OWNER       属主映像桶——真应用直连（R3）或回环直连（R4）；
 *   OWNER_VIA   属主映像桶 + via proxy 导出标志——目标端口∈代理
 *               端口集的显示标注（R4），计数仍进属主。
 *
 * via 标志取舍成文：标志按「目标端口∈代理端口集」独立谓词成立，
 * 不限于回环——直连恰好命中代理端口的远端同样标注（8 行真值表
 * 见 test_traffic.c）。标志是显示面，不是计数分叉。
 */

#ifndef RS_TRAFFIC_H
#define RS_TRAFFIC_H

#include "RsProto.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 归账判定：三输入谓词 → RS_TRAFFIC_BUCKET_* 桶。
 *   ownerIsProxy   属主进程映像名命中代理进程集（映像名末段忽略
 *                  大小写匹配——与内核 RsIsSystemBypass 同语义；
 *                  名单匹配面在调用方，本函数只吃布尔）
 *   isLoopback     回环流（引擎 ALE FLAGS 字段的 IS_LOOPBACK 位）
 *   portInProxySet 目标（远端）端口∈代理端口集
 * 纯函数、零全局状态、零 CRT；非 0/1 输入按真值化处理（防御引擎
 * 字段直取的病株值）。 */
RS_U32 rs_traffic_bucket(RS_U32 ownerIsProxy,
                         RS_U32 isLoopback,
                         RS_U32 portInProxySet);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* RS_TRAFFIC_H */
