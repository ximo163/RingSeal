/*
 * RsFont.cpp — 系统字体 fallback 链 + FontAwesome 图标合并。
 *
 * 主链（所有者裁定）：Segoe UI → Microsoft YaHei UI（微软雅黑）。
 * glyph ranges 用 GetGlyphRangesChineseSimplifiedCommon——覆盖 ASCII +
 * 常用 2500 简体汉字，界面文案与日志片段的中文部分不会出豆腐块。
 *
 * 实现注意：imgui v1.92+ 的 AddFontFromFileTTF 内部会读文件并转交
 * 所有权，直接给它路径即可；图标字体同理，但路径在 exe 旁的 fonts/
 * 子目录（vcxproj 的 PostBuild 把 vendored TTF 复制到那里）。
 */

#include "RsFont.h"

#include <cstdio>

#include <windows.h>

#include "../third_party/fontawesome/IconsFontAwesome6.h"

namespace
{
    struct FontCandidate
    {
        const wchar_t* file_name;   /* %WINDIR%\Fonts 下的文件名 */
        const char*    debug_name;  /* 日志用 */
    };

    bool FileExists(const wchar_t* path)
    {
        DWORD attr = GetFileAttributesW(path);
        return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
    }

    /* 在 %WINDIR%\Fonts 下拼出完整路径。 */
    bool BuildSystemFontPath(wchar_t* out, size_t out_cap, const wchar_t* file_name)
    {
        wchar_t fonts_dir[MAX_PATH];
        UINT n = GetWindowsDirectoryW(fonts_dir, MAX_PATH);
        if (n == 0 || n >= MAX_PATH)
            return false;
        int written = _snwprintf_s(out, out_cap, _TRUNCATE, L"%s\\Fonts\\%s", fonts_dir, file_name);
        return written > 0;
    }
}

bool RsFont::LoadDefaultChain(ImGuiIO& io, const wchar_t* exe_dir)
{
    ImFontAtlas* atlas = io.Fonts;

    /* 中文常用集 ranges：ASCII + 半角全角 + 日文假名 + 2500 常用简体汉字。
     * 注意：ranges 数据由 atlas 静态持有，GetGlyphRanges* 返回的是静态
     * 存储，无需自管生命周期。 */
    const ImWchar* ranges = atlas->GetGlyphRangesChineseSimplifiedCommon();

    /* 主字体裁定（v1）：界面主语言是中文。用链上第一个**含中文字形**
     * 的字体做唯一主字体——msyh.ttc 在中文系统是标配；Segoe UI 排在其后
     * 仅在找不到雅黑时的英文系统上岗（此时界面中文豆腐块属可接受降级，
     * 但字体本身是无衬线，不违反基线）。合并方案（Segoe 西文 + 雅黑
     * 中文 MergeMode）被否掉：imgui 合并是全覆盖语义，雅黑的 ASCII
     * 会覆盖 Segoe 的同段字形，英文观感反而受损。
     * 任何系统无衬线字体都没找到时返回 false——按基线不允许降级
     * ProggyClean，调用方按初始化失败处理。 */
    constexpr FontCandidate kCjkChain[] = {
        { L"msyh.ttc",   "Microsoft YaHei UI" },
        { L"msyh.ttf",   "Microsoft YaHei" },
        { L"Deng.ttf",   "DengXian" },
        { L"segoeui.ttf","Segoe UI (no CJK)" },
        { L"simsun.ttc", "SimSun (last resort)" },
    };
    bool found = false;
    for (const FontCandidate& cand : kCjkChain)
    {
        wchar_t path[MAX_PATH];
        if (!BuildSystemFontPath(path, MAX_PATH, cand.file_name) || !FileExists(path))
            continue;

        ImFontConfig cfg;
        cfg.FontLoaderFlags = 0; /* freetype 默认 hinting；微调挂点保留 */
        char path_utf8[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, path, -1, path_utf8, sizeof(path_utf8), nullptr, nullptr);

        ImFont* font = atlas->AddFontFromFileTTF(path_utf8, BaseSizePixels, &cfg, ranges);
        if (font == nullptr)
            continue;
        found = true;
        break;
    }
    if (!found)
        return false;

    /* FontAwesome 图标合并——MergeMode 进主字体。图标字体是私有使用区
     * codepoint（U+E005–U+F8FF），与文字 ranges 不冲突。找不到图标文件
     * 不致命：界面以文字降级运行。 */
    if (exe_dir != nullptr)
    {
        wchar_t icon_path[MAX_PATH];
        _snwprintf_s(icon_path, MAX_PATH, _TRUNCATE, L"%s\\fonts\\fa-solid-900.ttf", exe_dir);
        if (FileExists(icon_path))
        {
            static const ImWchar icon_ranges[] = { ICON_MIN_FA, ICON_MAX_16_FA, 0 };
            ImFontConfig icon_cfg;
            icon_cfg.MergeMode = true;
            icon_cfg.PixelSnapH = true;
            icon_cfg.GlyphOffset.y = 1.0f; /* 视觉对齐：图标略下沉居中 */
            icon_cfg.RasterizerMultiply = 1.0f;
            char icon_path_utf8[MAX_PATH * 3];
            WideCharToMultiByte(CP_UTF8, 0, icon_path, -1, icon_path_utf8, sizeof(icon_path_utf8), nullptr, nullptr);
            atlas->AddFontFromFileTTF(icon_path_utf8, BaseSizePixels * IconSizeScale, &icon_cfg, icon_ranges);
            /* 失败静默降级——无图标不阻塞界面（#9/#10 排版时自行兜底）。 */
        }
    }

    return true;
}
