/*
 * RsTheme.cpp — 风格基线的 ImGuiStyle/ImGuiCol 落表实现。
 * 常量定义见 RsTheme.h；本文件只负责把它们写进 style，不产生第二处魔法数。
 */

#include "RsTheme.h"

void RsTheme::Apply(ImGuiStyle& style)
{
    /* 间距（较默认放大 30%–50%，数值见 RsTheme.h 注释） */
    style.WindowPadding     = ImVec2(Metrics::WindowPaddingX, Metrics::WindowPaddingY);
    style.FramePadding      = ImVec2(Metrics::FramePaddingX, Metrics::FramePaddingY);
    style.ItemSpacing       = ImVec2(Metrics::ItemSpacingX, Metrics::ItemSpacingY);
    style.ItemInnerSpacing  = ImVec2(Metrics::ItemInnerSpacingX, Metrics::ItemInnerSpacingY);
    style.CellPadding       = ImVec2(Metrics::CellPaddingX, Metrics::CellPaddingY);
    style.IndentSpacing     = Metrics::IndentSpacing;
    style.ScrollbarSize     = Metrics::ScrollbarSize;
    style.GrabMinSize       = Metrics::GrabMinSize;

    /* 圆角（4–8px 区间） */
    style.WindowRounding    = Rounding::Window;
    style.ChildRounding     = Rounding::Child;
    style.FrameRounding     = Rounding::Frame;
    style.PopupRounding     = Rounding::Popup;
    style.ScrollbarRounding = Rounding::Scrollbar;
    style.GrabRounding      = Rounding::Grab;
    style.TabRounding       = Rounding::Tab;

    /* 边框与对齐 */
    style.WindowBorderSize  = 1.0f;
    style.ChildBorderSize   = 1.0f;
    style.FrameBorderSize   = 0.0f;
    style.PopupBorderSize   = 1.0f;
    style.TabBorderSize     = 0.0f;
    style.WindowTitleAlign  = ImVec2(0.5f, 0.5f);
    style.WindowMenuButtonPosition = ImGuiDir_None;
    style.DisabledAlpha     = 0.55f;

    ImVec4* c = style.Colors;

    /* 文本 */
    c[ImGuiCol_Text]                  = Color::Text;
    c[ImGuiCol_TextDisabled]          = Color::TextDisabled;
    c[ImGuiCol_TextLink]              = Color::Accent;

    /* 底与边 */
    c[ImGuiCol_WindowBg]              = Color::WindowBg;
    c[ImGuiCol_ChildBg]               = Color::ChildBg;
    c[ImGuiCol_PopupBg]               = Color::PopupBg;
    c[ImGuiCol_Border]                = Color::Border;
    c[ImGuiCol_BorderShadow]          = ImVec4(0, 0, 0, 0);

    /* 帧控件（按钮/输入框/复选框底） */
    c[ImGuiCol_FrameBg]               = Color::FrameBg;
    c[ImGuiCol_FrameBgHovered]        = Color::FrameBgHover;
    c[ImGuiCol_FrameBgActive]         = Color::FrameBgActive;

    /* 标题栏 */
    c[ImGuiCol_TitleBg]               = Color::WindowBg;
    c[ImGuiCol_TitleBgActive]         = Color::PopupBg;
    c[ImGuiCol_TitleBgCollapsed]      = Color::WindowBg;
    c[ImGuiCol_MenuBarBg]             = Color::PopupBg;

    /* 滚动条 */
    c[ImGuiCol_ScrollbarBg]           = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_ScrollbarGrab]         = ImVec4(1.0f, 1.0f, 1.0f, 0.14f);
    c[ImGuiCol_ScrollbarGrabHovered]  = ImVec4(1.0f, 1.0f, 1.0f, 0.22f);
    c[ImGuiCol_ScrollbarGrabActive]   = ImVec4(1.0f, 1.0f, 1.0f, 0.30f);

    /* 高亮控件——全部走柔和强调色，**无默认亮蓝** */
    c[ImGuiCol_CheckMark]             = Color::Accent;
    c[ImGuiCol_SliderGrab]            = Color::Accent;
    c[ImGuiCol_SliderGrabActive]      = Color::AccentActive;
    c[ImGuiCol_Button]                = Color::AccentDim;
    c[ImGuiCol_ButtonHovered]         = Color::AccentHover;
    c[ImGuiCol_ButtonActive]          = Color::AccentActive;
    c[ImGuiCol_Header]                = Color::AccentDim;
    c[ImGuiCol_HeaderHovered]         = Color::AccentHover;
    c[ImGuiCol_HeaderActive]          = Color::AccentActive;
    c[ImGuiCol_Separator]             = Color::Border;
    c[ImGuiCol_SeparatorHovered]      = Color::AccentDim;
    c[ImGuiCol_SeparatorActive]       = Color::Accent;
    c[ImGuiCol_ResizeGrip]            = Color::AccentDim;
    c[ImGuiCol_ResizeGripHovered]     = Color::AccentHover;
    c[ImGuiCol_ResizeGripActive]      = Color::AccentActive;

    /* 页签 */
    c[ImGuiCol_Tab]                   = ImVec4(Color::AccentDim.x, Color::AccentDim.y, Color::AccentDim.z, 0.18f);
    c[ImGuiCol_TabHovered]            = Color::AccentHover;
    c[ImGuiCol_TabSelected]           = Color::AccentDim;
    c[ImGuiCol_TabSelectedOverline]   = Color::Accent;
    c[ImGuiCol_TabDimmed]             = ImVec4(Color::AccentDim.x, Color::AccentDim.y, Color::AccentDim.z, 0.10f);
    c[ImGuiCol_TabDimmedSelected]     = ImVec4(Color::AccentDim.x, Color::AccentDim.y, Color::AccentDim.z, 0.14f);

    /* 表格 */
    c[ImGuiCol_TableHeaderBg]         = Color::CardBg;
    c[ImGuiCol_TableBorderStrong]     = Color::BorderStrong;
    c[ImGuiCol_TableBorderLight]      = Color::Border;
    c[ImGuiCol_TableRowBg]            = ImVec4(0, 0, 0, 0);
    c[ImGuiCol_TableRowBgAlt]         = ImVec4(1.0f, 1.0f, 1.0f, 0.022f);

    /* 选中与导航 */
    c[ImGuiCol_TextSelectedBg]        = Color::AccentDim;
    c[ImGuiCol_NavCursor]             = Color::Accent;

    /* 拖拽 */
    c[ImGuiCol_DragDropTarget]        = Color::Warning;
    c[ImGuiCol_DragDropTargetBg]      = ImVec4(0, 0, 0, 0);

    /* 其他 */
    c[ImGuiCol_PlotLines]             = Color::TextDim;
    c[ImGuiCol_PlotLinesHovered]      = Color::Accent;
    c[ImGuiCol_PlotHistogram]         = Color::Accent;
    c[ImGuiCol_PlotHistogramHovered]  = Color::AccentHover;
    c[ImGuiCol_ModalWindowDimBg]      = ImVec4(0, 0, 0, 0.55f);
}
