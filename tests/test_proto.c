/*
 * test_proto.c — 契约层 RS_POP_MESSAGE 扩展槽位的编译期/运行期锁
 * （issue #9 协议扩展：common 只加不改）。
 *
 * 锁什么：
 *   1. 追加槽位的偏移在 ask 成员之后、声明序与契约注释一致（只加不改
 *      的铁律——改动既有字段偏移会破坏已出厂两侧的二进制兼容）；
 *   2. 新增消息类型/事件类别取值不与既有值碰撞；
 *   3. 六决策取值 1..6 与 popup 按钮表的一一对应前提（review 对照面）。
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

    if (failures == 0) {
        printf("test_proto: all passed\n");
        return 0;
    }
    printf("test_proto: %d failure(s)\n", failures);
    return 1;
}
