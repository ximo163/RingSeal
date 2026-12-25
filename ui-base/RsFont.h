/*
 * RsFont.h — 字体链与图标加载（UI 风格基线第 1 条）。
 *
 * 基线要求（所有者裁定）：
 *   - **禁默认 ProggyClean 点阵**——运行时加载系统无衬线字体：
 *     Segoe UI 主字体 + Microsoft YaHei UI 以 MergeMode 合并
 *     （v1.93.1 首源优先语义下拉丁/数字出 Segoe、CJK 出雅黑，
 *     互不覆盖；Segoe 缺席时雅黑升为单主字体），glyph ranges 含
 *     中文常用集（GetGlyphRangesChineseSimplifiedCommon 起）；
 *   - imgui_freetype 抗锯齿必开（IMGUI_ENABLE_FREETYPE 已在 vendored
 *     imconfig.h 打开）；
 *   - FontAwesome Free 图标字体经 MergeMode 合并进主字体，ICON_FA_* 常量
 *     见 third_party/fontawesome/IconsFontAwesome6.h。
 *
 * 版权面：仓内不分发系统字体资产——主链运行时从 %WINDIR%\Fonts 读；
 * FontAwesome solid TTF 是 CC BY 4.0 已 vendored，运行时从可执行文件旁
 * 的 fonts/fa-solid-900.ttf 读取（vcxproj 里有复制步骤）；找不到图标字体
 * 不致命——无图标降级运行，主字体缺失才返回 false。
 */

#pragma once

#include "imgui.h"

namespace RsFont
{
    /* 主字体像素高度的基线（未乘 DPI 缩放——缩放由 ImGui 的
     * FontScaleDpi/ScaleAllSizes 处理，见 RsApp）。 */
    inline constexpr float BaseSizePixels = 16.0f;

    /* 加载主字体 fallback 链并合并 FontAwesome 图标。
     * 成功返回 true 且 io.Fonts 的默认字体就绪；返回 false 表示任何系统
     * 字体都没加载到（调用方应视为初始化失败——裸 ProggyClean 落在界面
     * 上违反基线第 1 条，不允许降级到它）。
     * exe_dir 为可执行文件所在目录（用于定位 fonts/fa-solid-900.ttf），
     * 由 RsApp 在初始化时传入。 */
    bool LoadDefaultChain(ImGuiIO& io, const wchar_t* exe_dir);

    /* 图标字体合并时的纵向微调（FontAwesome 字形比方块字略小，略放大
     * 一点视觉对齐）。 */
    inline constexpr float IconSizeScale = 1.15f;
}
