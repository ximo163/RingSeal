/*
 * RsFont.cpp — 系统字体 fallback 链 + FontAwesome 图标合并。
 *
 * 主链（所有者裁定，按字面落地）：Segoe UI 主字体 → Microsoft YaHei UI
 * （微软雅黑）以 MergeMode 合并。glyph ranges 用
 * GetGlyphRangesChineseSimplifiedCommon——覆盖 ASCII + 半角全角 +
 * 日文假名 + 2500 常用简体汉字，界面文案与日志片段的中文部分不会出
 * 豆腐块。v1.93.1 的合并语义是逐 codepoint、首源优先（详见
 * LoadDefaultChain 处注释）：拉丁/数字/半角标点出 Segoe，CJK 由雅黑
 * 补齐，互不覆盖。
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
        bool          has_cjk;      /* 是否自带中文字形（决定主/合并角色） */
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

    /* 主链（所有者裁定，按字面落地）：Segoe UI → Microsoft YaHei UI。
     * v1.93.1 的合并语义是**逐 codepoint、首源优先**，不是旧 atlas 的
     * 物理覆写：ImFontBaked_BuildLoadGlyph 按 font->Sources（= AddFont
     * 顺序）取第一个含该字形的源，已烘焙的 codepoint 后续源不再改写
     * （FindGlyph 查表短路）；DX11 的 legacy 预载路径
     * （ImFontAtlasBuildLegacyPreloadAllGlyphRanges）同样按源序。因此
     * 裁定链可以按字面落：Segoe 作主字体，雅黑 MergeMode 合并——
     * 拉丁/数字/半角标点出 Segoe，CJK 由雅黑补齐，互不覆盖。
     * Segoe 缺席的机器上雅黑升为单主字体（拉丁也一并顶上）；表中
     * 再往后的 DengXian/SimSun 是裁定对之外的兜底，仅当前面全缺席时
     * 上岗。任何候选都没加载到时返回 false——按基线不允许降级
     * ProggyClean，调用方按初始化失败处理。 */
    constexpr FontCandidate kChain[] = {
        { L"segoeui.ttf", false, "Segoe UI" },
        { L"msyh.ttc",    true,  "Microsoft YaHei UI" },
        { L"msyh.ttf",    true,  "Microsoft YaHei" },
        { L"Deng.ttf",    true,  "DengXian" },
        { L"simsun.ttc",  true,  "SimSun" },
    };
    const FontCandidate* primary = nullptr;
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
        primary = &cand;
        break;
    }
    if (primary == nullptr)
        return false;

    /* 裁定链第二级：主字体不含 CJK（即 Segoe 上岗）时，把雅黑以
     * MergeMode 合并进来补中文段。首源优先语义下主字体已含的
     * codepoint 不会被合并源覆盖，故合并传同一份中文常用集 ranges，
     * legacy 预载按源序把 Segoe 缺的字形 build 时一次烘齐；合并源
     * 显式同 SizePixels（ref_size 相同，布局 scale=1，字形按各自基线
     * 落位，无需 GlyphOffset）。雅黑缺席时顺次 DengXian/SimSun 兜底；
     * 全部缺席则界面以西文字体运行、不按失败处理——该装机面上中文
     * 本就无字体可渲染，杀掉整个应用只会更糟。 */
    if (!primary->has_cjk)
    {
        for (const FontCandidate& cand : kChain)
        {
            if (!cand.has_cjk)
                continue;
            wchar_t path[MAX_PATH];
            if (!BuildSystemFontPath(path, MAX_PATH, cand.file_name) || !FileExists(path))
                continue;

            char path_utf8[MAX_PATH * 3];
            WideCharToMultiByte(CP_UTF8, 0, path, -1, path_utf8, sizeof(path_utf8), nullptr, nullptr);

            ImFontConfig merge_cfg;
            merge_cfg.MergeMode = true;
            merge_cfg.FontLoaderFlags = 0;
            if (atlas->AddFontFromFileTTF(path_utf8, BaseSizePixels, &merge_cfg, ranges) != nullptr)
                break; /* 链上第一个合并成功即止——更后的只是兜底 */
            /* 加载失败继续试下一个兜底（AddFont 内部有回滚，不留残源） */
        }
    }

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
