/*
 * RsDraw.cpp — 微装饰与插值助手的实现。
 * 渐变走顶点着色（ShadeVertsLinearColorGradientKeepAlpha 是 imgui 内部
 * 助手，经 imgui_internal.h 暴露，上游自己在 ColorEdit 等处也这么用），
 * 圆角用 PathRect + PathFillConvex，二者组合出圆角渐变底。
 */

#include "RsDraw.h"

#include <cmath>

#include "imgui_internal.h" /* ShadeVertsLinearColorGradientKeepAlpha */

namespace
{
    ImU32 Col32(const ImVec4& v)
    {
        return ImGui::ColorConvertFloat4ToU32(v);
    }

    /* 指数趋近核心：dt 内收敛比例为 1 - exp(-dt / tau)。 */
    float DecayFactor(float time_constant, float dt)
    {
        if (time_constant <= 0.0f)
            return 1.0f;
        return 1.0f - expf(-dt / time_constant);
    }
}

float RsDraw::Toward(float value, float target, float time_constant, float dt)
{
    float k = DecayFactor(time_constant, dt);
    return value + (target - value) * k;
}

ImVec4 RsDraw::TowardColor(const ImVec4& value, const ImVec4& target, float time_constant, float dt)
{
    float k = DecayFactor(time_constant, dt);
    return ImVec4(
        value.x + (target.x - value.x) * k,
        value.y + (target.y - value.y) * k,
        value.z + (target.z - value.z) * k,
        value.w + (target.w - value.w) * k);
}

ImU32 RsDraw::TowardColorU32(ImU32 value, ImU32 target, float time_constant, float dt)
{
    ImVec4 v = ImGui::ColorConvertU32ToFloat4(value);
    ImVec4 t = ImGui::ColorConvertU32ToFloat4(target);
    return Col32(TowardColor(v, t, time_constant, dt));
}

void RsDraw::FillRoundedGradient(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max,
                                 ImU32 top, ImU32 bottom, float rounding)
{
    if (dl == nullptr)
        return;
    /* 先用纯色（top）铺圆角矩形，再对新增顶点做纵向渐变着色。
     * alpha 通道不动——两端的 alpha 用 top 的（渐变主要诉求是 RGB）。*/
    int vtx_start = dl->VtxBuffer.Size;
    dl->AddRectFilled(p_min, p_max, top, rounding);
    int vtx_end = dl->VtxBuffer.Size;
    if (vtx_end > vtx_start)
    {
        ImGui::ShadeVertsLinearColorGradientKeepAlpha(dl, vtx_start, vtx_end,
                                                      ImVec2(p_min.x, p_min.y),
                                                      ImVec2(p_min.x, p_max.y),
                                                      top, bottom);
    }
}

void RsDraw::Card(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max,
                  float rounding, ImU32 fill_top, ImU32 fill_bottom, ImU32 border)
{
    if (dl == nullptr)
        return;

    if (fill_top == 0)
    {
        /* 默认：CardBg 顶部微亮、底部回归，1–2% 的明度差即"质感" */
        ImVec4 t = RsTheme::Color::CardBgHover;
        ImVec4 b = RsTheme::Color::CardBg;
        fill_top = Col32(t);
        fill_bottom = Col32(b);
    }
    if (fill_bottom == 0)
        fill_bottom = fill_top;
    if (border == 0)
        border = Col32(RsTheme::Color::Border);

    FillRoundedGradient(dl, p_min, p_max, fill_top, fill_bottom, rounding);
    dl->AddRect(p_min, p_max, border, rounding, 1.0f);
}

void RsDraw::SeparatorLine(ImDrawList* dl, const ImVec2& p_min, const ImVec2& p_max, ImU32 color)
{
    if (dl == nullptr)
        return;
    if (color == 0)
        color = Col32(RsTheme::Color::Border);
    /* 1px 线画在 y 中点；两端各缩 1px 避免贴在圆角上出尖角 */
    float y = floorf((p_min.y + p_max.y) * 0.5f) + 0.5f;
    dl->AddLine(ImVec2(p_min.x + 1.0f, y), ImVec2(p_max.x - 1.0f, y), color, 1.0f);
}

bool RsDraw::Toggle(ImDrawList* dl, const ImVec2& pos, const ImVec2& size_in,
                    bool value, float* anim, const char* id)
{
    ImVec2 size = size_in;
    if (size.x <= 0.0f) size.x = 38.0f;
    if (size.y <= 0.0f) size.y = 22.0f;

    /* 命中测试：以 pos..pos+size 为交互区。用 InvisibleButton 拿标准
     * 的 hovered/active/clicked 语义——需要 imgui 的 item 体系，
     * 因此本函数必须在 imgui 窗口上下文里调用（dl 只负责绘制）。 */
    ImGui::SetCursorScreenPos(pos);
    ImGui::InvisibleButton(id, size);
    bool clicked = ImGui::IsItemClicked();
    bool hovered = ImGui::IsItemHovered();
    bool held    = ImGui::IsItemActive();

    /* 驱动过渡状态：目标值是开关态（0/1），悬停时轨道微亮另算。 */
    if (anim != nullptr)
    {
        float target = value ? 1.0f : 0.0f;
        *anim = Toward(*anim, target, RsTheme::Motion::HoverFade, ImGui::GetIO().DeltaTime);
    }
    float t = anim != nullptr ? *anim : (value ? 1.0f : 0.0f);
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;

    /* 轨道颜色：off=FrameBg，on=Accent；之间插值。悬停/按住再叠加明度。 */
    ImVec4 track_off = RsTheme::Color::FrameBgHover;
    ImVec4 track_on  = RsTheme::Color::Accent;
    ImVec4 track = ImVec4(
        track_off.x + (track_on.x - track_off.x) * t,
        track_off.y + (track_on.y - track_off.y) * t,
        track_off.z + (track_on.z - track_off.z) * t,
        1.0f);
    if (held)
    {
        track.x *= 0.92f; track.y *= 0.92f; track.z *= 0.92f;
    }
    else if (hovered)
    {
        track.x = track.x + (1.0f - track.x) * 0.10f;
        track.y = track.y + (1.0f - track.y) * 0.10f;
        track.z = track.z + (1.0f - track.z) * 0.10f;
    }

    float radius = size.y * 0.5f;
    if (dl != nullptr)
    {
        /* 轨道 */
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y), Col32(track), radius);
        /* 滑块：x 位置随 t 从左到右，直径 = 轨道高 - 2*2px 边距 */
        float knob_d = size.y - 4.0f;
        float travel = size.x - knob_d - 4.0f;
        float knob_x = pos.x + 2.0f + travel * t;
        float knob_y = pos.y + size.y * 0.5f;
        ImU32 knob_col = Col32(ImVec4(0.96f, 0.96f, 0.98f, 1.0f));
        dl->AddCircleFilled(ImVec2(knob_x + knob_d * 0.5f, knob_y), knob_d * 0.5f, knob_col, 0);
    }

    return clicked;
}
