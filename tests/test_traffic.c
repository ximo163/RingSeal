/*
 * test_traffic.c — 流量归账判定纯函数 rs_traffic_bucket 的真值表锁
 * （issue #27：先红后绿——本文件与实现 common/RsTraffic.{h,c} 同批成文，
 *  语义先钉死在测试里；改判定面必先改本表）。
 *
 * 锁什么（R2/R3/R4 三条归账语义的全部输入组合，八行穷举无遗漏）：
 *   R2 代理进程集内进程（ownerIsProxy=1）：
 *     - 回环远端 → SKIP：代理收下的回环腿不计——真应用的客户端流
 *       已在应用侧计过，回环再计即双计（R1 回环双腿模型）；
 *     - 非回环远端 → RELAY：代理重发的 WAN 流量归独立 @relay 桶，
 *       不摊给应用、也不隐藏；
 *   R3 非代理、非回环 → OWNER：按属主映像计（真应用直连）；
 *   R4 非代理、回环 → OWNER：按属主映像计；其中目标端口∈代理
 *     端口集的流归 OWNER_VIA 桶（导出行带 via proxy 标志——显示
 *     标注面，计数仍进属主，非计数分叉）；
 *   via 标志取舍成文（与 RsTraffic.h 头注一致）：标志按「目标端口∈
 *     代理端口集」独立谓词成立，不限于回环——直连恰好命中代理端口
 *     的远端同样标注（R3 非回环行也走 OWNER_VIA）。
 */

#include <stdio.h>

#include "RsTraffic.h"

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++failures;                                                 \
        }                                                               \
    } while (0)

/* 桶常量域锁：SKIP 取 0（缺省色 = 不计——未同步代理面/病株输入落到
 * SKIP 语义面由调用方缺省值保证）；四值互异（桶判定输出域穷尽、
 * 无歧义）；OWNER 桶两形态（带/不带 via 标志）都非 0、都非 RELAY。 */
static void
check_constants (void)
{
    CHECK(RS_TRAFFIC_BUCKET_SKIP == 0u);
    CHECK(RS_TRAFFIC_BUCKET_OWNER != 0u);
    CHECK(RS_TRAFFIC_BUCKET_OWNER_VIA != 0u);
    CHECK(RS_TRAFFIC_BUCKET_RELAY != 0u);

    CHECK(RS_TRAFFIC_BUCKET_OWNER != RS_TRAFFIC_BUCKET_OWNER_VIA);
    CHECK(RS_TRAFFIC_BUCKET_OWNER != RS_TRAFFIC_BUCKET_RELAY);
    CHECK(RS_TRAFFIC_BUCKET_OWNER_VIA != RS_TRAFFIC_BUCKET_RELAY);

    CHECK(RS_TRAFFIC_BUCKET_SKIP != RS_TRAFFIC_BUCKET_OWNER);
    CHECK(RS_TRAFFIC_BUCKET_SKIP != RS_TRAFFIC_BUCKET_OWNER_VIA);
    CHECK(RS_TRAFFIC_BUCKET_SKIP != RS_TRAFFIC_BUCKET_RELAY);

    /* @relay 保留名锁：窄串成文（契约头注铁律——宽字面量两态宽度
     * 不一），内核消费侧零扩展成宽串。 */
    {
        const char *name = RS_TRAFFIC_RELAY_NAME;
        const char expect[] = "@relay";
        int i;

        for (i = 0; name[i] != '\0' || expect[i] != '\0'; i++) {
            if (name[i] != expect[i]) {
                break;
            }
        }
        CHECK(name[i] == '\0' && expect[i] == '\0');
    }
}

int main(void)
{
    /* ---- 八行真值表：三输入全组合 → 唯一合法桶 ---- */
    CHECK(rs_traffic_bucket(1u, 1u, 0u) == RS_TRAFFIC_BUCKET_SKIP);      /* R2 回环腿 */
    CHECK(rs_traffic_bucket(1u, 1u, 1u) == RS_TRAFFIC_BUCKET_SKIP);      /* R2 回环腿 */
    CHECK(rs_traffic_bucket(1u, 0u, 0u) == RS_TRAFFIC_BUCKET_RELAY);     /* R2 WAN 腿 */
    CHECK(rs_traffic_bucket(1u, 0u, 1u) == RS_TRAFFIC_BUCKET_RELAY);     /* R2 WAN 腿 */
    CHECK(rs_traffic_bucket(0u, 0u, 0u) == RS_TRAFFIC_BUCKET_OWNER);     /* R3 直连 */
    CHECK(rs_traffic_bucket(0u, 0u, 1u) == RS_TRAFFIC_BUCKET_OWNER_VIA);  /* R3+via 标志 */
    CHECK(rs_traffic_bucket(0u, 1u, 0u) == RS_TRAFFIC_BUCKET_OWNER);     /* R4 回环直连 */
    CHECK(rs_traffic_bucket(0u, 1u, 1u) == RS_TRAFFIC_BUCKET_OWNER_VIA);  /* R4 经代理 */

    /* 输入布尔化的健壮性：非 0/1 值按真值化处理（调用方从引擎字段
     * 直取 RS_U32，防御 2/0x80000000 一类病株值跑出真值表）。 */
    CHECK(rs_traffic_bucket(2u, 3u, 5u) == RS_TRAFFIC_BUCKET_SKIP);
    CHECK(rs_traffic_bucket(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu) ==
          RS_TRAFFIC_BUCKET_SKIP);
    CHECK(rs_traffic_bucket(0xFFFFFFFFu, 0u, 0u) == RS_TRAFFIC_BUCKET_RELAY);
    CHECK(rs_traffic_bucket(0u, 0xFFFFFFFFu, 0u) == RS_TRAFFIC_BUCKET_OWNER);
    CHECK(rs_traffic_bucket(0u, 0u, 0xFFFFFFFFu) == RS_TRAFFIC_BUCKET_OWNER_VIA);

    /* 纯函数确定性（零全局状态的同义锁）：重复调用同参同果 */
    CHECK(rs_traffic_bucket(0u, 1u, 1u) == rs_traffic_bucket(0u, 1u, 1u));
    CHECK(rs_traffic_bucket(1u, 0u, 1u) == rs_traffic_bucket(1u, 0u, 1u));

    check_constants();

    if (failures == 0) {
        printf("test_traffic: all passed\n");
        return 0;
    }
    printf("test_traffic: %d failure(s)\n", failures);
    return 1;
}
