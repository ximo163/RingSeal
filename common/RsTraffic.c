/*
 * RsTraffic.c — rs_traffic_bucket 实现（issue #27）。
 *
 * 纯函数、零全局状态、零 CRT：内核（KTraffic.c）与用户态同语义
 * 编译。真值表锁死在 tests/test_traffic.c（先红后绿）——改判定面
 * 必先改测试，两侧同步。
 */

#include "RsTraffic.h"

RS_U32
rs_traffic_bucket (
    RS_U32 ownerIsProxy,
    RS_U32 isLoopback,
    RS_U32 portInProxySet
    )
{
    if (ownerIsProxy != 0u) {
        /* R2：代理进程集内进程——回环腿 SKIP（真应用客户端流已计，
         * 防双计），非回环 WAN 腿 RELAY（独立 @relay 桶）。 */
        return (isLoopback != 0u) ? RS_TRAFFIC_BUCKET_SKIP
                                 : RS_TRAFFIC_BUCKET_RELAY;
    }

    /* R3/R4：非代理进程——计属主映像；目标端口∈代理端口集走
     * OWNER_VIA（via proxy 显示标志，取舍见 RsTraffic.h 头注：
     * 独立谓词，不限回环）。 */
    return (portInProxySet != 0u) ? RS_TRAFFIC_BUCKET_OWNER_VIA
                                 : RS_TRAFFIC_BUCKET_OWNER;
}
