/*
 * RsDraw.h — ImDrawList 微装饰封装与 DeltaTime 插值助手（UI 风格基线
 * 第 3 条）。
 *
 * 两套能力：
 *   1. 绘制封装——圆角卡片（描边 + 可选渐变底）、分隔线、平滑开关等，
 *      全部走 ImDrawList 原语，业务窗口不直接拼 low-level 顶点；
 *   2. 插值助手——颜色/标量朝目标值按 DeltaTime 平滑逼近（悬停淡入、
 *      页面切换过渡），用法：把 RsDraw::Anim 作为控件状态的一份子
 *      （static 或成员），每帧调用 Toward。
 *
 * 不做生硬跳变：任何 hover/press/切换的视觉变化都应经这里的助手过渡。
 */

#pragma once

#include "imgui.h"

#include "RsTheme.h"

namespace RsDraw
{
    /* ---- 插值助手 ----------------------------------------------------
     * 指数趋近（frame-rate independent）：value 以约 time_constant 秒
     * 收敛到 target。用法：
     *   static float hover = 0.0f;
     *   hover = RsDraw::Toward(hover, ImGui::IsItemHovered() ? 1.0f : 0.0f,
     *                          RsTheme::Motion::HoverFade, io.DeltaTime);
     * 返回收敛后的新值。time_constant 取 RsTheme::Motion 里的常量。 */
    float Toward(float value, float target, float time_constant, float dt);

    /* ImVec4 版本（颜色过渡）——逐通道 Toward。 */
    ImVec4 TowardColor(const ImVec4& value, const ImVec4& target, float time_constant, float dt);

    /* 便捷：直接返回 ImU32 的过渡色。alpha 也参与过渡。 */
    ImU32 TowardColorU32(ImU32 value, ImU32 target, float time_constant, float dt);

    /* ---- 绘制封装 ---------------------------------------------------- */

    /* 圆角卡片：渐变底（top/bottom 两色纵向插值）+ 发丝描边。
     * rounding 默认 RsTheme::Rounding::Card；描边色默认 Color::Border。
     * 业务侧典型用法：在 BeginChild 或裸布局区画底层装饰。 */
    void Card(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max,
              float rounding = RsTheme::Rounding::Card,
              ImU32 fill_top = 0, ImU32 fill_bottom = 0,
              ImU32 border = 0);
    /* fill/border 传 0 时用 RsTheme 默认（CardBg 渐变 + Border）。 */

    /* 单线条分隔线（1px，带左右留白渐隐）。 */
    void SeparatorLine(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max,
                       ImU32 color = 0);

    /* 平滑开关（toggle）：Parsec 风格的胶囊开关。value 为当前状态，
     * anim 为调用方持有的过渡状态（0..1，用 Toward 驱动；本函数内部
     * 也会按 hovered/pressed 语义驱动 anim——把 anim 的读写都交给本
     * 函数即可，调用方只需在多次调用间持久化它）。
     * 返回 true 表示本帧被点击、value 应翻转（本函数不改 value，状态
     * 归调用方）。size 传 ImVec2(0,0) 用默认尺寸（38x22）。 */
    bool Toggle(ImDrawList* dl, const ImVec2& pos, const ImVec2& size,
                bool value, float* anim, const char* id);

    /* 渐变填充圆角矩形（基础件，Card 的底层）。 */
    void FillRoundedGradient(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max,
                             ImU32 top, ImU32 bottom, float rounding);
}
