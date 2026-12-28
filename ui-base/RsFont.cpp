/*
 * RsFont.cpp — 系统字体 fallback 链 + FontAwesome 图标合并。
 *
 * 主链（2026-12-25 裁定，CLAUDE.md「UI 风格基线」第 1 条）：微软雅黑
 * （msyh）首位，Segoe UI 作纯英文系统降级位。glyph ranges 用
 * GetGlyphRangesChineseSimplifiedCommon——覆盖 ASCII + 半角全角 +
 * 日文假名 + 2500 常用简体汉字，界面文案与日志片段的中文部分不会出
 * 豆腐块。v1.93.1 的合并语义是逐 codepoint、首源优先（详见
 * LoadDefaultChain 处注释）：雅黑首位则 ASCII 与 CJK 同走雅黑，
 * 整体字形统一。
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
        const char*    debug_name;  /* 调试标注用 */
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

    /* 主链（2026-12-25 裁定，CLAUDE.md「UI 风格基线」第 1 条）：雅黑
     * （msyh）首位，Segoe UI 作纯英文系统降级位。v1.93.1 的合并语义
     * 是**逐 codepoint、首源优先**，不是旧 atlas 的物理覆写：
     * ImFontBaked_BuildLoadGlyph 按 font->Sources（= AddFont 顺序）取
     * 第一个含该字形的源，已烘焙的 codepoint 后续源不再改写
     * （FindGlyph 查表短路）；DX11 的 legacy 预载路径
     * （ImFontAtlasBuildLegacyPreloadAllGlyphRanges）同样按源序。雅黑
     * 自带完整 ASCII 且主字体加载即作链上首源，故雅黑首位下拉丁/数字/
     * 半角标点同走雅黑——裁定语义「整体字形统一」正赖此成立，无需再
     * 合并任何西文字体。链序：msyh.ttc/msyh.ttf 首位；Segoe 只在全部
     * CJK 候选（雅黑、DengXian、SimSun——中文 Windows 装机面至少有其
     * 一）缺席的纯英文系统上才轮到上岗，作降级位；DengXian/SimSun 是
     * CJK 兜底，排在 Segoe 之前以保双语界面字形统一。任何候选都没
     * 加载到时返回 false——按基线不允许降级 ProggyClean，调用方按
     * 初始化失败处理。 */
    constexpr FontCandidate kChain[] = {
        { L"msyh.ttc",    "Microsoft YaHei UI" },
        { L"msyh.ttf",    "Microsoft YaHei" },
        { L"Deng.ttf",    "DengXian" },
        { L"simsun.ttc",  "SimSun" },
        { L"segoeui.ttf", "Segoe UI" },
    };
    bool loaded = false;
    for (const FontCandidate& cand : kChain)
    {
        wchar_t path[MAX_PATH];
        if (!BuildSystemFontPath(path, MAX_PATH, cand.file_name) || !FileExists(path))
            continue;

        char path_utf8[MAX_PATH * 3];
        WideCharToMultiByte(CP_UTF8, 0, path, -1, path_utf8, sizeof(path_utf8), nullptr, nullptr);

        ImFontConfig cfg;
        cfg.FontLoaderFlags = 0; /* freetype 默认 hinting；微调挂点保留 */
        if (atlas->AddFontFromFileTTF(path_utf8, BaseSizePixels, &cfg, ranges) == nullptr)
            continue; /* 文件在但加载失败（损坏/权限）——顺延到链上下一个 */
        loaded = true;
        break;
    }
    if (!loaded)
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
