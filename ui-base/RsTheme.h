/*
 * RsTheme.h — RingSeal UI 风格基线（所有者 2026-12-21 裁定，参照 Parsec
 * 客户端的现代质感）。popup 与 gui 一体适用，**风格常量只此一份**——
 * 业务窗口里不许散写魔法数，要调风格改这里。
 *
 * 三条基线（issue #11 验收基线）：
 *   1. 字体/图标——禁默认 ProggyClean 点阵，系统无衬线 fallback 链 +
 *      FontAwesome 图标合并（落在 RsFont）；
 *   2. 间距与圆角——WindowPadding/FramePadding/ItemSpacing 较 ImGui 默认
 *      放大 30%–50%；按钮/卡片圆角 4–8px；低饱和暗色底 + 柔和强调色，
 *      禁默认亮蓝高亮（本文件的常量与 RsTheme::Apply）；
 *   3. 微装饰与动效——卡片边框/渐变/自定义控件经 ImDrawList（落在
 *      RsDraw），悬停/切换用 DeltaTime 插值（落在 RsDraw 的插值助手）。
 *
 * vendored 对账基准：Dear ImGui v1.93.1（third_party/README.md 有完整表）。
 */

#pragma once

#include "imgui.h"

namespace RsTheme
{
    /* ---- 配色（低饱和暗色，#18181B / #1E1E2E 一系底色 + 柔和强调色）----
     * 全部集中在此：业务代码要颜色走 RsTheme::Color::* 或 ImGuiCol_*，
     * 禁止就地写 ImVec4 魔法值。 */
    namespace Color
    {
        /* 底色阶梯——从窗口底到浮层，逐级略亮 */
        inline constexpr ImVec4 WindowBg     = ImVec4(0.094f, 0.094f, 0.106f, 1.00f); /* #18181B */
        inline constexpr ImVec4 ChildBg      = ImVec4(0.110f, 0.110f, 0.125f, 1.00f); /* #1C1C20 附近 */
        inline constexpr ImVec4 PopupBg      = ImVec4(0.118f, 0.118f, 0.180f, 1.00f); /* #1E1E2E */
        inline constexpr ImVec4 CardBg       = ImVec4(0.145f, 0.145f, 0.165f, 1.00f); /* 卡片底 */
        inline constexpr ImVec4 CardBgHover  = ImVec4(0.170f, 0.170f, 0.195f, 1.00f);
        inline constexpr ImVec4 Border       = ImVec4(1.000f, 1.000f, 1.000f, 0.065f); /* 发丝边 */
        inline constexpr ImVec4 BorderStrong = ImVec4(1.000f, 1.000f, 1.000f, 0.120f);

        /* 强调色——柔和蓝紫，**非默认亮蓝**（ImGui 默认高亮 ≈ #4296FA /
         * (0.26,0.59,0.98)，本基线明确弃用） */
        inline constexpr ImVec4 Accent       = ImVec4(0.486f, 0.494f, 0.859f, 1.00f); /* #7C7EDB 柔和蓝紫 */
        inline constexpr ImVec4 AccentHover  = ImVec4(0.565f, 0.572f, 0.910f, 1.00f);
        inline constexpr ImVec4 AccentActive = ImVec4(0.412f, 0.420f, 0.780f, 1.00f);
        inline constexpr ImVec4 AccentDim    = ImVec4(0.486f, 0.494f, 0.859f, 0.28f); /* 选中底色 */

        /* 文本 */
        inline constexpr ImVec4 Text         = ImVec4(0.898f, 0.898f, 0.918f, 1.00f); /* #E5E5EA */
        inline constexpr ImVec4 TextDim      = ImVec4(0.620f, 0.620f, 0.660f, 1.00f);
        inline constexpr ImVec4 TextDisabled = ImVec4(0.420f, 0.420f, 0.460f, 1.00f);

        /* 语义色——低饱和，告警不刺眼 */
        inline constexpr ImVec4 Success      = ImVec4(0.420f, 0.741f, 0.541f, 1.00f); /* #6BBD8A */
        inline constexpr ImVec4 Warning      = ImVec4(0.878f, 0.706f, 0.361f, 1.00f); /* #E0B45C */
        inline constexpr ImVec4 Danger       = ImVec4(0.839f, 0.435f, 0.463f, 1.00f); /* #D66F76 */

        /* 帧控件底（输入框/按钮未悬停态） */
        inline constexpr ImVec4 FrameBg      = ImVec4(1.000f, 1.000f, 1.000f, 0.045f);
        inline constexpr ImVec4 FrameBgHover = ImVec4(1.000f, 1.000f, 1.000f, 0.080f);
        inline constexpr ImVec4 FrameBgActive= ImVec4(1.000f, 1.000f, 1.000f, 0.110f);

        /* 亮色活动件（开关滑块/旋钮等）——近白不透明，基座内控件专用 */
        inline constexpr ImVec4 Knob         = ImVec4(0.960f, 0.960f, 0.980f, 1.00f);
    }

    /* ---- 间距（较 ImGui 默认放大 30%–50%）----
     * ImGui 默认：WindowPadding (8,8)，FramePadding (4,3)，ItemSpacing (8,4)，
     * ItemInnerSpacing (4,4)，IndentSpacing 21，ScrollbarSize 14，GrabMinSize 12。*/
    namespace Metrics
    {
        inline constexpr float WindowPaddingX    = 12.0f; /* +50% */
        inline constexpr float WindowPaddingY    = 12.0f; /* +50% */
        inline constexpr float FramePaddingX     = 6.0f;  /* +50% */
        inline constexpr float FramePaddingY     = 4.0f;  /* +33% */
        inline constexpr float ItemSpacingX      = 11.0f; /* +38% */
        inline constexpr float ItemSpacingY      = 6.0f;  /* +50% */
        inline constexpr float ItemInnerSpacingX = 6.0f;  /* +50% */
        inline constexpr float ItemInnerSpacingY = 6.0f;  /* +50% */
        inline constexpr float IndentSpacing     = 24.0f;
        inline constexpr float ScrollbarSize     = 15.0f;
        inline constexpr float GrabMinSize       = 14.0f;
        inline constexpr float CellPaddingX      = 6.0f;
        inline constexpr float CellPaddingY      = 4.0f;
    }

    /* ---- 圆角（按钮/卡片 4–8px 区间）---- */
    namespace Rounding
    {
        inline constexpr float Window    = 8.0f;
        inline constexpr float Child     = 6.0f;
        inline constexpr float Frame     = 5.0f;  /* 按钮/输入框 */
        inline constexpr float Popup     = 6.0f;
        inline constexpr float Scrollbar = 6.0f;
        inline constexpr float Grab      = 5.0f;
        inline constexpr float Tab       = 5.0f;
        inline constexpr float Card      = 8.0f;  /* RsDraw 卡片 */
    }

    /* ---- 动效时长（秒），RsDraw 插值助手的默认参数 ---- */
    namespace Motion
    {
        inline constexpr float HoverFade    = 0.12f; /* 悬停淡入淡出 */
        inline constexpr float PageSwitch   = 0.18f; /* 页面/页签切换 */
        inline constexpr float PressFlash   = 0.08f; /* 按下反馈 */
    }

    /* 把以上常量写进 ImGuiStyle 并铺开 ImGuiCol 配色表。
     * 在 CreateContext 之后、首帧之前调用一次；dpi 缩放在外面自行
     * ScaleAllSizes（ RsApp 壳负责）。 */
    void Apply(ImGuiStyle& style);
}
