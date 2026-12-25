/*
 * PopUi.cpp — 待决窗口渲染（Dear ImGui）：信息卡片 + 六按钮 + 倒计时。
 *
 * 风格纪律：一切颜色/圆角/间距取 RsTheme 常量（风格基线只此一份，
 * CLAUDE.md 裁定）；微装饰（卡片底、倒计时进度条）经 RsDraw/ImDrawList；
 * 图标取 FontAwesome（合并进主字体，RsFont 加载；缺席时字形为豆腐不致命，
 * 文案本身仍完整表意）。
 *
 * 倒计时与内核超时的一致性（issue 验收点，注释成文）：
 *   内核 KCommAsk 等 gAskTimeoutMs（缺省 20000ms，注册表 AskTimeoutMs
 *   可调）；服务等弹框回执 RS_POPUP_WAIT_TIMEOUT_MS（同义同源缺省，
 *   RsProto.h 成文）；弹框倒计时取同一 RS_POPUP_WAIT_TIMEOUT_MS——
 *   三条时钟同源同长，弹框先收口（到 0 发 RS_DEC_ALLOW_ONCE 默认决策），
 *   与内核超时行为一致（KCommAsk 头注：超时按缺省放行收口），回执到达
 *   时服务/内核两侧都还在窗口内，时序不错位。内核侧注册表调短的场景
 *   按 RsProto.h RS_POPUP_WAIT_TIMEOUT_MS 段成文取舍：弹框 v1 固定取
 *   缺省，迟到回执由服务无害化。
 */

#include "PopPipe.h"

#include <cstdio>
#include <cstring>
#include <cmath>

#include "imgui.h"

#include "../third_party/fontawesome/IconsFontAwesome6.h"

#include "../ui-base/RsTheme.h"
#include "../ui-base/RsDraw.h"

extern "C" {
#include "RsProto.h"
}

namespace
{
    /* 布局常量：窗口逻辑尺寸与 PopMain 的 RsApp::Desc 一致（逻辑像素，
     * DPI 缩放由壳处理）。卡片内边距等间距值取 RsTheme::Metrics 体系，
     * 不在此另立魔法数——下列仅为排版结构尺寸（行列宽高），非风格常量。 */
    constexpr float kWindowW   = 520.0f;
    constexpr float kCardPadX  = RsTheme::Metrics::WindowPaddingX;
    constexpr float kBtnH      = 34.0f;
    constexpr float kBtnW      = 236.0f; /* 两列排布的单按钮宽 */

    struct UiState
    {
        RS_KERNEL_ASK ask;      /* 当前待决（BeginAsk 抄录） */
        float         remainMs; /* 倒计时余额：每帧 DeltaTime 累减 */
        float         appear;   /* 登场淡入进度 0..1 */
        float         btnAnim[6]; /* 六按钮各自的悬停/按下过渡态 */
    };

    UiState g_ui;

    /* RS_WCHAR（恒 16 位）→ UTF-8：ImGui 文本域是 UTF-8。
     * 定宽转换不依赖 wchar_t 宽度（契约头注的铁律）。 */
    void WideToUtf8(const RS_WCHAR* in, char* out, size_t outCap)
    {
        if (outCap == 0)
            return;
        out[0] = '\0';
        if (in == NULL)
            return;
        size_t o = 0;
        for (size_t k = 0; in[k] != 0 && o + 4 < outCap; ++k)
        {
            unsigned int cp = in[k];
            if (cp < 0x80u)
            {
                out[o++] = (char)cp;
            }
            else if (cp < 0x800u)
            {
                out[o++] = (char)(0xC0u | (cp >> 6));
                out[o++] = (char)(0x80u | (cp & 0x3Fu));
            }
            else if (cp >= 0xD800u && cp <= 0xDBFFu &&
                     in[k + 1] >= 0xDC00u && in[k + 1] <= 0xDFFFu)
            {
                /* 代理对：16 位定宽域里的增补字符（emoji 等） */
                unsigned int hi = cp, lo = in[++k];
                unsigned int full = 0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u);
                out[o++] = (char)(0xF0u | (full >> 18));
                out[o++] = (char)(0x80u | ((full >> 12) & 0x3Fu));
                out[o++] = (char)(0x80u | ((full >> 6) & 0x3Fu));
                out[o++] = (char)(0x80u | (full & 0x3Fu));
            }
            else
            {
                out[o++] = (char)(0xE0u | (cp >> 12));
                out[o++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                out[o++] = (char)(0x80u | (cp & 0x3Fu));
            }
        }
        out[o] = '\0';
    }

    /* 目标串省略号化：超过 maxChars（按字节近似）时中段截断加 "…"，
     * 悬停 tooltip 给全文（issue 原文：过长加省略号、悬停 tooltip 给全文）。
     * 省略用尾部截断——路径的头（盘符/根）与尾（文件名/端口）都有信息量，
     * 中段省略保两端。 */
    void Ellipsize(const char* full, char* out, size_t outCap, size_t maxChars)
    {
        if (outCap == 0)
            return;
        out[0] = '\0';
        if (full == NULL)
            return;
        size_t len = std::strlen(full);
        if (len <= maxChars || maxChars < 12)
        {
            size_t n = len < outCap - 1 ? len : outCap - 1;
            std::memcpy(out, full, n);
            out[n] = '\0';
            return;
        }
        /* 头 60% 尾 40%，中段 "…"（U+2026 的三字节 UTF-8 串手写） */
        size_t head = (maxChars - 3) * 3 / 5;
        size_t tail = (maxChars - 3) - head;
        size_t o = 0;
        for (size_t k = 0; k < head && o + 1 < outCap; ++k)
            out[o++] = full[k];
        if (o + 3 < outCap)
        {
            out[o++] = (char)0xE2;
            out[o++] = (char)0x80;
            out[o++] = (char)0xA6; /* … U+2026 */
        }
        for (size_t k = len - tail; k < len && o + 1 < outCap; ++k)
            out[o++] = full[k];
        out[o] = '\0';
    }

    /* 操作类别文案（issue：什么操作——读/写/改 或 联网） */
    const char* OpLabel(const RS_KERNEL_ASK& ask)
    {
        if (ask.kind == RS_KIND_NET)
            return "联网访问";
        switch (ask.op)
        {
        case RS_FILEOP_READ:   return "读取文件";
        case RS_FILEOP_WRITE:  return "写入文件";
        case RS_FILEOP_MODIFY: return "修改文件";
        default:               return "文件访问";
        }
    }

    const char* OpIcon(const RS_KERNEL_ASK& ask)
    {
        return ask.kind == RS_KIND_NET ? ICON_FA_GLOBE : ICON_FA_FOLDER_OPEN;
    }

    /* 六决策按钮表：与 RS_DEC_* 一一对应（issue 验收点——次序/取值
     * 即数组下标 +1，review 对照 common/RsProto.h 第 75–80 行）。
     * accent=true 为放行系（Success 色），false 为禁止系（Danger 色）——
     * 「禁/放行用强调色区分」（issue 原文）。 */
    struct DecBtn
    {
        RS_U32      dec;
        const char* icon;
        const char* label;
        bool        accent;
    };

    constexpr DecBtn kButtons[6] = {
        { RS_DEC_ALLOW_ONCE,   ICON_FA_CHECK,        "放行本次",           true  },
        { RS_DEC_BLOCK_ONCE,   ICON_FA_XMARK,        "禁止本次",           false },
        { RS_DEC_ALLOW_ALL,    ICON_FA_SHIELD,       "放行此软件全部",     true  },
        { RS_DEC_BLOCK_ALL,    ICON_FA_BAN,          "禁止此软件全部",     false },
        { RS_DEC_ALLOW_TARGET, ICON_FA_BULLSEYE,     "仅允许此目标",       true  },
        { RS_DEC_BLOCK_TARGET, ICON_FA_LOCK,         "永久禁止此目标",     false },
    };

    ImU32 Col32(ImVec4 c)
    {
        return ImGui::ColorConvertFloat4ToU32(c);
    }

    /* 单个决策按钮：自绘底（ImDrawList 圆角矩形 + 过渡态）+ 图标文案。
     * 不用 ImGui::Button 的默认肤——默认 ButtonActive 高亮蓝在基线禁用面，
     * 自绘全程走 RsTheme 语义色。 */
    bool DecisionButton(const DecBtn& btn, int idx, ImVec2 pos, ImVec2 size, float dt)
    {
        char id[32];
        std::snprintf(id, sizeof(id), "##dec%u", btn.dec);
        ImGui::SetCursorScreenPos(pos);
        ImGui::InvisibleButton(id, size);
        bool clicked = ImGui::IsItemClicked();
        bool hovered = ImGui::IsItemHovered();
        bool held    = ImGui::IsItemActive();

        /* 悬停/按下过渡（风格基线第 3 条：不做生硬跳变） */
        float target = held ? 1.0f : (hovered ? 0.6f : 0.0f);
        g_ui.btnAnim[idx] = RsDraw::Toward(g_ui.btnAnim[idx], target,
                                           RsTheme::Motion::HoverFade, dt);
        float t = g_ui.btnAnim[idx];

        ImVec4 base  = RsTheme::Color::FrameBg;
        ImVec4 glow  = btn.accent ? RsTheme::Color::Success : RsTheme::Color::Danger;
        /* 底色：FrameBg → 语义色之间按过渡态插值（按住最深、悬停中间） */
        float mixv = t * 0.85f;
        ImVec4 fill = ImVec4(
            base.x + (glow.x - base.x) * mixv,
            base.y + (glow.y - base.y) * mixv,
            base.z + (glow.z - base.z) * mixv,
            base.w + (1.0f - base.w) * t);
        /* 描边随过渡态显影 */
        ImVec4 edge = ImVec4(glow.x, glow.y, glow.z, 0.18f + 0.5f * t);

        ImDrawList* dl = ImGui::GetWindowDrawList();
        dl->AddRectFilled(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                          Col32(fill), RsTheme::Rounding::Frame);
        dl->AddRect(pos, ImVec2(pos.x + size.x, pos.y + size.y),
                    Col32(edge), RsTheme::Rounding::Frame, 1.0f);

        /* 图标 + 文案：左图标右文字，整体水平居中 */
        char caption[96];
        std::snprintf(caption, sizeof(caption), "%s  %s", btn.icon, btn.label);
        ImVec2 ts = ImGui::CalcTextSize(caption);
        ImVec2 tp = ImVec2(pos.x + (size.x - ts.x) * 0.5f,
                           pos.y + (size.y - ts.y) * 0.5f);
        /* 文字保持 Text 色——低饱和基线不需要反白 */
        dl->AddText(tp, Col32(RsTheme::Color::Text), caption);
        return clicked;
    }
}

void PopUi::BeginAsk(const RS_KERNEL_ASK& ask)
{
    g_ui.ask      = ask;
    g_ui.remainMs = (float)RS_POPUP_WAIT_TIMEOUT_MS;
    g_ui.appear   = 0.0f;
    for (int k = 0; k < 6; ++k)
        g_ui.btnAnim[k] = 0.0f;
}

float PopUi::AppearProgress()
{
    return g_ui.appear;
}

RS_U32 PopUi::RenderFrame()
{
    ImGuiIO& io = ImGui::GetIO();
    float dt = io.DeltaTime;

    /* 倒计时：每帧 DeltaTime 累减（issue 原文语义）。到 0 发默认决策
     * RS_DEC_ALLOW_ONCE——与内核超时行为一致（本文件头注成文段）。 */
    if (g_ui.remainMs > 0.0f)
        g_ui.remainMs -= dt * 1000.0f;
    if (g_ui.remainMs <= 0.0f)
        return RS_DEC_ALLOW_ONCE;

    /* 登场淡入（PageSwitch 时长常量驱动） */
    g_ui.appear = RsDraw::Toward(g_ui.appear, 1.0f, RsTheme::Motion::PageSwitch, dt);

    /* 壳窗口即客户区全幅：ImGui 窗口铺满，去装饰 */
    ImGui::SetNextWindowPos(ImVec2(0, 0));
    ImGui::SetNextWindowSize(io.DisplaySize);
    ImGuiWindowFlags wflags = ImGuiWindowFlags_NoDecoration |
                              ImGuiWindowFlags_NoMove |
                              ImGuiWindowFlags_NoSavedSettings |
                              ImGuiWindowFlags_NoBringToFrontOnFocus;
    if (!ImGui::Begin("##ringsealpop", NULL, wflags))
    {
        ImGui::End();
        return 0;
    }

    RS_U32 picked = 0;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float alpha = g_ui.appear < 0.0f ? 0.0f : (g_ui.appear > 1.0f ? 1.0f : g_ui.appear);

    /* ---- 顶部倒计时进度条（宽度即剩余比例）---- */
    {
        ImVec2 wp = ImGui::GetWindowPos();
        float frac = g_ui.remainMs / (float)RS_POPUP_WAIT_TIMEOUT_MS;
        if (frac < 0.0f) frac = 0.0f;
        if (frac > 1.0f) frac = 1.0f;
        float barH = 3.0f;
        /* 余额 < 25% 时由 Accent 渐向 Warning 告警（低饱和，不刺眼） */
        ImVec4 barCol = RsTheme::Color::Accent;
        if (frac < 0.25f)
        {
            float u = 1.0f - frac / 0.25f;
            barCol = ImVec4(
                RsTheme::Color::Accent.x + (RsTheme::Color::Warning.x - RsTheme::Color::Accent.x) * u,
                RsTheme::Color::Accent.y + (RsTheme::Color::Warning.y - RsTheme::Color::Accent.y) * u,
                RsTheme::Color::Accent.z + (RsTheme::Color::Warning.z - RsTheme::Color::Accent.z) * u,
                1.0f);
        }
        ImVec4 track = RsTheme::Color::FrameBg;
        track.w *= alpha;
        barCol.w *= alpha;
        dl->AddRectFilled(wp, ImVec2(wp.x + kWindowW, wp.y + barH), Col32(track));
        if (frac > 0.0f)
            dl->AddRectFilled(wp, ImVec2(wp.x + kWindowW * frac, wp.y + barH),
                              Col32(barCol), 0.0f);
    }

    ImGui::PushStyleVar(ImGuiStyleVar_Alpha, alpha);

    /* ---- 标题行：盾图标 + 「权限请求」+ 剩余秒数 ---- */
    ImGui::Spacing();
    {
        char title[64];
        std::snprintf(title, sizeof(title), "%s  权限请求", ICON_FA_SHIELD);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Accent);
        ImGui::TextUnformatted(title);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        /* 剩余秒数右对齐 */
        char secs[32];
        std::snprintf(secs, sizeof(secs), "%s %.0f 秒后自动放行",
                      ICON_FA_CLOCK,
                      (double)(floorf(g_ui.remainMs / 1000.0f + 0.5f)));
        float tw = ImGui::CalcTextSize(secs).x;
        ImGui::SetCursorPosX(kWindowW - kCardPadX - tw - ImGui::GetStyle().WindowPadding.x);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(secs);
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();

    /* ---- 信息卡片：哪个软件 / 什么操作 / 什么目标 ---- */
    {
        ImVec2 cardMin = ImGui::GetCursorScreenPos();
        float cardW = kWindowW - kCardPadX * 2.0f - ImGui::GetStyle().WindowPadding.x * 2.0f;
        float rowH = ImGui::GetTextLineHeightWithSpacing();
        float cardH = rowH * 3.0f + RsTheme::Metrics::FramePaddingY * 4.0f + 14.0f;
        RsDraw::Card(dl, cardMin, ImVec2(cardMin.x + cardW, cardMin.y + cardH));

        ImGui::BeginGroup();
        ImGui::Indent(RsTheme::Metrics::FramePaddingX);
        ImGui::Spacing();

        char procUtf8[RS_PROCESS_MAX * 3];
        char tgtUtf8[RS_TARGET_MAX * 3];
        WideToUtf8(g_ui.ask.process, procUtf8, sizeof(procUtf8));
        WideToUtf8(g_ui.ask.target, tgtUtf8, sizeof(tgtUtf8));

        /* 行 1：软件（进程映像全路径，过长省略 + tooltip 全文） */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(ICON_FA_DESKTOP "  软件");
        ImGui::PopStyleColor();
        ImGui::SameLine(110.0f);
        {
            char ell[256];
            Ellipsize(procUtf8, ell, sizeof(ell), 60);
            ImGui::TextUnformatted(ell);
            if (ImGui::IsItemHovered() && std::strlen(procUtf8) > 60)
                ImGui::SetTooltip("%s", procUtf8);
        }

        /* 行 2：操作类别 */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        char opCap[64];
        std::snprintf(opCap, sizeof(opCap), "%s  操作", OpIcon(g_ui.ask));
        ImGui::TextUnformatted(opCap);
        ImGui::PopStyleColor();
        ImGui::SameLine(110.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Warning);
        ImGui::TextUnformatted(OpLabel(g_ui.ask));
        ImGui::PopStyleColor();

        /* 行 3：目标 */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(ICON_FA_BULLSEYE "  目标");
        ImGui::PopStyleColor();
        ImGui::SameLine(110.0f);
        {
            char ell[256];
            Ellipsize(tgtUtf8, ell, sizeof(ell), 60);
            ImGui::TextUnformatted(ell);
            if (ImGui::IsItemHovered() && std::strlen(tgtUtf8) > 60)
                ImGui::SetTooltip("%s", tgtUtf8);
        }

        ImGui::Unindent(RsTheme::Metrics::FramePaddingX);
        ImGui::EndGroup();
        ImGui::SetCursorScreenPos(ImVec2(cardMin.x, cardMin.y + cardH));
    }

    ImGui::Spacing();
    ImGui::Spacing();

    /* ---- 六按钮（两列三行）——与 RS_DEC_* 1..6 一一对应 ---- */
    {
        float baseX = ImGui::GetCursorScreenPos().x;
        float baseY = ImGui::GetCursorScreenPos().y;
        float colGap = RsTheme::Metrics::ItemSpacingX;
        float rowGap = RsTheme::Metrics::ItemSpacingY;
        for (int k = 0; k < 6; ++k)
        {
            float x = baseX + (k % 2) * (kBtnW + colGap);
            float y = baseY + (k / 2) * (kBtnH + rowGap);
            if (DecisionButton(kButtons[k], k, ImVec2(x, y), ImVec2(kBtnW, kBtnH), dt))
                picked = kButtons[k].dec;
        }
        /* 占位推进光标（InvisibleButton 不推）；末尾补一行间距让底注与
         * 按钮行分开 */
        ImGui::SetCursorScreenPos(ImVec2(baseX, baseY + 3.0f * (kBtnH + rowGap) + rowGap));
    }

    /* ---- 底注：默认行为说明（与内核超时一致的明示）---- */
    ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
    ImGui::TextUnformatted("倒计时结束未选择时按「放行本次」处理（与内核超时行为一致）");
    ImGui::PopStyleColor();

    ImGui::PopStyleVar();
    ImGui::End();
    return picked;
}
