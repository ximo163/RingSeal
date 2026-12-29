/*
 * test_proto.c — 契约层 RS_POP_MESSAGE 扩展槽位的编译期/运行期锁
 * （issue #9 协议扩展：common 只加不改）。
 *
 * 锁什么：
 *   1. 追加槽位的偏移在 ask 成员之后、声明序与契约注释一致（只加不改
 *      的铁律——改动既有字段偏移会破坏已出厂两侧的二进制兼容）；
 *   2. 新增消息类型/事件类别取值不与既有值碰撞；
 *   3. 六决策取值 1..6 与 popup 按钮表的一一对应前提（review 对照面）。
 *   issue #27 追加（先红后绿）：流量统计面三消息值（8/9/10）、容量钉
 *   （RS_KCHAIN_MAX/RS_WIRE_PROXY_MAX/RS_WIRE_PROXY_PORTS_MAX/
 *   RS_WIRE_TRAFFIC_MAX）、归账桶取值域、三走线结构的声明序偏移与
 *   尺寸算术锁。
 */

#include <stdio.h>
#include <stddef.h>

#include "RsProto.h"

static int failures = 0;

#define CHECK(cond)                                                     \
    do {                                                                \
        if (!(cond)) {                                                  \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);      \
            ++failures;                                                 \
        }                                                               \
    } while (0)

int main(void)
{
    /* ---- 1. 追加槽位偏移：在 ask 之后、按声明序单调递升 ---- */
    size_t base = offsetof(RS_POP_MESSAGE, ask) + sizeof(RS_KERNEL_ASK);
    CHECK(offsetof(RS_POP_MESSAGE, clipMode) == base);
    CHECK(offsetof(RS_POP_MESSAGE, ownerPid) >
          offsetof(RS_POP_MESSAGE, clipMode));
    CHECK(offsetof(RS_POP_MESSAGE, eventKind) >
          offsetof(RS_POP_MESSAGE, ownerPid));
    CHECK(offsetof(RS_POP_MESSAGE, reserved) >
          offsetof(RS_POP_MESSAGE, eventKind));
    CHECK(offsetof(RS_POP_MESSAGE, processImage) >
          offsetof(RS_POP_MESSAGE, reserved));

    /* issue #6 追加槽位：严格在 processImage 之后、按声明序单调递升 */
    CHECK(offsetof(RS_POP_MESSAGE, clipTargetPid) ==
          offsetof(RS_POP_MESSAGE, processImage) +
          sizeof(((RS_POP_MESSAGE *)0)->processImage));
    CHECK(offsetof(RS_POP_MESSAGE, clipFlags) >
          offsetof(RS_POP_MESSAGE, clipTargetPid));
    CHECK(offsetof(RS_POP_MESSAGE, clipTarget) >
          offsetof(RS_POP_MESSAGE, clipFlags));
    CHECK(offsetof(RS_POP_MESSAGE, clipText) >
          offsetof(RS_POP_MESSAGE, clipTarget));
    CHECK(offsetof(RS_POP_MESSAGE, clipText) +
          sizeof(((RS_POP_MESSAGE *)0)->clipText) <=
          sizeof(RS_POP_MESSAGE));

    /* 既有字段原位不动（只加不改的反向锁：偏移不得漂移） */
    CHECK(offsetof(RS_POP_MESSAGE, msgType) == 0);
    CHECK(offsetof(RS_POP_MESSAGE, decision) == sizeof(RS_U32));
    CHECK(offsetof(RS_POP_MESSAGE, ask) ==
          offsetof(RS_POP_MESSAGE, serial) + sizeof(RS_U64));

    /* 对齐：最大标量 8 字节——整体尺寸是 8 的倍数（契约头注铁律） */
    CHECK(sizeof(RS_POP_MESSAGE) % 8u == 0u);

    /* clipText 容量钉住成文上限（+1 是 NUL 槽；改容量即改协议——
     * 本测试是「先红后绿」的锁） */
    CHECK(sizeof(((RS_POP_MESSAGE *)0)->clipText) ==
          (RS_CLIP_TEXT_MAX + 1u) * sizeof(RS_WCHAR));

    /* ---- 2. 消息类型取值：新增两值与既有三值互异 ---- */
    CHECK(RS_POP_CLIP_EVENT != RS_POP_REGISTER);
    CHECK(RS_POP_CLIP_EVENT != RS_POP_ASK);
    CHECK(RS_POP_CLIP_EVENT != RS_POP_DECISION);
    CHECK(RS_POP_CLIP_MODE  != RS_POP_REGISTER);
    CHECK(RS_POP_CLIP_MODE  != RS_POP_ASK);
    CHECK(RS_POP_CLIP_MODE  != RS_POP_DECISION);
    CHECK(RS_POP_CLIP_MODE  != RS_POP_CLIP_EVENT);

    /* 事件类别两值互异且非 0（0 是帧内未用域的缺省色） */
    CHECK(RS_CLIP_EVENT_KEY != 0u);
    CHECK(RS_CLIP_EVENT_CHANGE != 0u);
    CHECK(RS_CLIP_EVENT_KEY != RS_CLIP_EVENT_CHANGE);

    /* ---- 3. 六决策取值 1..6 连续（popup 按钮表按下标 +1 对照的前提） ---- */
    CHECK(RS_DEC_ALLOW_ONCE   == 1u);
    CHECK(RS_DEC_BLOCK_ONCE   == 2u);
    CHECK(RS_DEC_ALLOW_ALL    == 3u);
    CHECK(RS_DEC_BLOCK_ALL    == 4u);
    CHECK(RS_DEC_ALLOW_TARGET == 5u);
    CHECK(RS_DEC_BLOCK_TARGET == 6u);

    /* ---- 4. issue #27 追加：消息类型三值与既有 1..7 及彼此互异 ---- */
    CHECK(RS_MSG_TRAFFIC_PULL  == 8u);
    CHECK(RS_MSG_PROXY_SYNC   == 9u);
    CHECK(RS_MSG_TRAFFIC_RESET == 10u);
    CHECK(RS_MSG_TRAFFIC_PULL  != RS_MSG_ASK_FILE);
    CHECK(RS_MSG_PROXY_SYNC   != RS_MSG_ASK_NET);
    CHECK(RS_MSG_TRAFFIC_RESET != RS_MSG_LOG_PULL);
    CHECK(RS_MSG_PROXY_SYNC   != RS_MSG_RULES_SET);
    CHECK(RS_MSG_TRAFFIC_RESET != RS_MSG_RULES_DEL);
    CHECK(RS_MSG_TRAFFIC_PULL  != RS_MSG_RULES_STATS);
    CHECK(RS_MSG_PROXY_SYNC   != RS_MSG_RULES_CLEAR);
    CHECK(RS_MSG_TRAFFIC_PULL  != RS_MSG_PROXY_SYNC);
    CHECK(RS_MSG_PROXY_SYNC   != RS_MSG_TRAFFIC_RESET);
    CHECK(RS_MSG_TRAFFIC_PULL  != RS_MSG_TRAFFIC_RESET);

    /* ---- 5. issue #27 容量钉（改容量即改协议——本测试是先红后绿的锁） */
    CHECK(RS_KCHAIN_MAX == 4u);            /* 发起链每进程层数上界 */
    CHECK(RS_WIRE_PROXY_MAX == 8u);        /* 代理进程集单批上限 */
    CHECK(RS_WIRE_PROXY_PORTS_MAX == 16u); /* 代理端口集单批上限 */
    CHECK(RS_WIRE_TRAFFIC_MAX == 32u);     /* 流量批单批行数上限 */

    /* 归账桶取值（真值表锁在 test_traffic.c，这里锁取值域互异性） */
    CHECK(RS_TRAFFIC_BUCKET_SKIP      == 0u);
    CHECK(RS_TRAFFIC_BUCKET_OWNER     == 1u);
    CHECK(RS_TRAFFIC_BUCKET_OWNER_VIA == 2u);
    CHECK(RS_TRAFFIC_BUCKET_RELAY     == 3u);

    /* ---- 6. issue #27 走线结构布局：声明序偏移单调、8 字节倍数、
     *          尺寸 = 声明成员尺寸和（防字段悄悄换位/插入/删改——
     *          只加不改铁律的反向锁） ---- */
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, bytesUp) == 0);
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, bytesDown) ==
          offsetof(RS_WIRE_TRAFFIC_ROW, bytesUp) + sizeof(RS_U64));
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, flows) ==
          offsetof(RS_WIRE_TRAFFIC_ROW, bytesDown) + sizeof(RS_U64));
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, flags) ==
          offsetof(RS_WIRE_TRAFFIC_ROW, flows) + sizeof(RS_U64));
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, reserved) ==
          offsetof(RS_WIRE_TRAFFIC_ROW, flags) + sizeof(RS_U32));
    CHECK(offsetof(RS_WIRE_TRAFFIC_ROW, image) ==
          offsetof(RS_WIRE_TRAFFIC_ROW, reserved) + sizeof(RS_U32));
    CHECK(sizeof(RS_WIRE_TRAFFIC_ROW) ==
          3u * sizeof(RS_U64) + 2u * sizeof(RS_U32) +
          RS_PROCESS_MAX * sizeof(RS_WCHAR));
    CHECK(sizeof(RS_WIRE_TRAFFIC_ROW) % 8u == 0u);

    CHECK(offsetof(RS_WIRE_TRAFFIC_BATCH, nextCursor) == 0);
    CHECK(offsetof(RS_WIRE_TRAFFIC_BATCH, count) ==
          offsetof(RS_WIRE_TRAFFIC_BATCH, nextCursor) + sizeof(RS_U64));
    CHECK(offsetof(RS_WIRE_TRAFFIC_BATCH, reserved) ==
          offsetof(RS_WIRE_TRAFFIC_BATCH, count) + sizeof(RS_U32));
    CHECK(offsetof(RS_WIRE_TRAFFIC_BATCH, rows) ==
          offsetof(RS_WIRE_TRAFFIC_BATCH, reserved) + sizeof(RS_U32));
    CHECK(sizeof(((RS_WIRE_TRAFFIC_BATCH *)0)->rows) ==
          RS_WIRE_TRAFFIC_MAX * sizeof(RS_WIRE_TRAFFIC_ROW));
    CHECK(sizeof(RS_WIRE_TRAFFIC_BATCH) ==
          sizeof(RS_U64) + 2u * sizeof(RS_U32) +
          RS_WIRE_TRAFFIC_MAX * sizeof(RS_WIRE_TRAFFIC_ROW));
    CHECK(sizeof(RS_WIRE_TRAFFIC_BATCH) % 8u == 0u);

    CHECK(offsetof(RS_WIRE_PROXY_SYNC, imageCount) == 0);
    CHECK(offsetof(RS_WIRE_PROXY_SYNC, portCount) ==
          offsetof(RS_WIRE_PROXY_SYNC, imageCount) + sizeof(RS_U32));
    CHECK(offsetof(RS_WIRE_PROXY_SYNC, images) ==
          offsetof(RS_WIRE_PROXY_SYNC, portCount) + sizeof(RS_U32));
    CHECK(offsetof(RS_WIRE_PROXY_SYNC, ports) ==
          offsetof(RS_WIRE_PROXY_SYNC, images) +
          RS_WIRE_PROXY_MAX * RS_PROCESS_MAX * sizeof(RS_WCHAR));
    CHECK(sizeof(RS_WIRE_PROXY_SYNC) ==
          2u * sizeof(RS_U32) +
          RS_WIRE_PROXY_MAX * RS_PROCESS_MAX * sizeof(RS_WCHAR) +
          RS_WIRE_PROXY_PORTS_MAX * sizeof(RS_U32));
    CHECK(sizeof(RS_WIRE_PROXY_SYNC) % 8u == 0u);

    /* 串字段容量钉住 RS_PROCESS_MAX（+1 NUL 槽语义在定宽数组内自明） */
    CHECK(sizeof(((RS_WIRE_TRAFFIC_ROW *)0)->image) ==
          RS_PROCESS_MAX * sizeof(RS_WCHAR));
    CHECK(sizeof(((RS_WIRE_PROXY_SYNC *)0)->images[0]) ==
          RS_PROCESS_MAX * sizeof(RS_WCHAR));

    if (failures == 0) {
        printf("test_proto: all passed\n");
        return 0;
    }
    printf("test_proto: %d failure(s)\n", failures);
    return 1;
}
