/*
 * GuiLogs.cpp — 日志页：时间/类别/操作/动作/进程/目标六列 + 进程过滤 +
 * 最近 200 条拉取 + 刷新按钮微动效（issue #10 功能面）。
 *
 * 「查看打开的指定软件在访问哪些文件夹」（issue 需求落点）：进程过滤框
 * 是本页的一等公民——过滤串命中进程列子串，配合类别=文件行即「指定
 * 软件在访问哪些文件夹」的答案面。
 *
 * time 字段语义：Unix epoch 秒（服务侧已换算墙钟，RsProto.h 契约注释
 * 细化，issue #10）——本页直接本地格式化，免再换算。服务版本早于
 * 该细化时 time 是中断时间计数（巨大数），格式化结果荒谬但无害
 * （v1 两端同仓发布，病态面不成文）。
 *
 * 拉取节奏：进入页签拉一次 + 手动刷新；不做周期轮询——日志查看是
 * 人驱动动作（「看看刚才谁在访问」），自动刷会打乱用户滚动阅读。
 * 拉取条数固定 200（issue 原文）。
 */

#include "GuiPipe.h"

#include <cstdio>
#include <cstring>
#include <ctime>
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
    struct LogsState
    {
        bool       loaded = false;
        GuiPipe::LogsResult snapshot;
        char       filter[256] = "";
        float      refreshAnim = 0.0f;  /* 刷新按钮悬停过渡 */
        float      spinPhase   = 0.0f;  /* 刷新微动效：点击后图标旋转一周的进程（0..1，0=静止） */
        char       lastError[256] = "";

        /* 在飞拉取（issue #36 异步化）：刷新点击即入队，完成帧落快照 */
        GuiPipe::PendingResult fetchPend;
        bool                   fetchInFlight = false;
    };

    LogsState g_ls;

    constexpr unsigned kFetchCount = 200u; /* issue 原文「拉取最近 200 条」 */

    bool ContainsCaseInsensitive(const char* haystack, const char* needle)
    {
        if (needle[0] == '\0')
            return true;
        size_t nlen = std::strlen(needle);
        size_t hlen = std::strlen(haystack);
        if (nlen > hlen)
            return false;
        for (size_t i = 0; i + nlen <= hlen; ++i)
        {
            bool hit = true;
            for (size_t j = 0; j < nlen; ++j)
            {
                char a = haystack[i + j];
                char b = needle[j];
                if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
                if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
                if (a != b)
                {
                    hit = false;
                    break;
                }
            }
            if (hit)
                return true;
        }
        return false;
    }

    /* 发起一次拉取（异步入队；在飞中重复发起是空操作） */
    void StartReload()
    {
        if (g_ls.fetchInFlight)
            return;
        GuiPipe::PendingResult p = GuiPipe::SubmitFetchLogs(kFetchCount);
        if (p.slot >= 0 || p.slot == -2)
        {
            g_ls.fetchPend = p;
            g_ls.fetchInFlight = true;
        }
    }

    /* 完成帧落状态：快照换面 + 错误行翻新 */
    void ApplyFetchResult(GuiPipe::LogsResult&& r)
    {
        g_ls.snapshot = std::move(r);
        g_ls.loaded = true;
        if (!g_ls.snapshot.ok)
        {
            std::snprintf(g_ls.lastError, sizeof(g_ls.lastError),
                          "拉取日志失败：%s", g_ls.snapshot.error.c_str());
        }
        else
        {
            g_ls.lastError[0] = '\0';
        }
    }

    /* epoch 秒 → "MM-DD HH:MM:SS"（本地时间）。0（换算病态/服务缺锚）
     * 显示 "—" ——假时间比缺席更糟糕。 */
    void FormatTime(RS_U64 epochSec, char* out, size_t cap)
    {
        if (cap == 0)
            return;
        out[0] = '\0';
        if (epochSec == 0)
        {
            std::snprintf(out, cap, "—");
            return;
        }
        time_t t = (time_t)epochSec;
        struct tm tmv;
        struct tm* p = localtime(&t);
        if (p == NULL)
        {
            std::snprintf(out, cap, "—");
            return;
        }
        tmv = *p;
        std::snprintf(out, cap, "%02d-%02d %02d:%02d:%02d",
                      tmv.tm_mon + 1, tmv.tm_mday,
                      tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
    }

    const char* OpLabel(RS_U32 kind, RS_U32 op)
    {
        if (kind == RS_KIND_NET)
            return "联网";
        switch (op)
        {
        case RS_FILEOP_READ:   return "读";
        case RS_FILEOP_WRITE:  return "写";
        case RS_FILEOP_MODIFY: return "改";
        default:               return "?";
        }
    }

    const char* ActionLabel(RS_U32 action)
    {
        return action == RS_ACTION_BLOCK ? "禁止" : "放行";
    }

    const ImVec4& ActionColor(RS_U32 action)
    {
        return action == RS_ACTION_BLOCK ? RsTheme::Color::Danger
                                         : RsTheme::Color::Success;
    }
}

void GuiLogs::Invalidate()
{
    g_ls.loaded = false;
}

void GuiLogs::RenderPage()
{
    ImGuiIO& io = ImGui::GetIO();
    float dt = io.DeltaTime;

    /* ---- 在飞拉取的完成消费（issue #36：UI 帧内只消费已到数据）---- */
    if (g_ls.fetchInFlight && GuiPipe::PollReady(g_ls.fetchPend))
    {
        ApplyFetchResult(GuiPipe::TakeLogs(g_ls.fetchPend));
        g_ls.fetchInFlight = false;
    }

    if (!g_ls.loaded && !g_ls.fetchInFlight)
        StartReload();

    /* ---- 工具行：过滤框 + 刷新（带微动效）+ 说明 ----
     * 布局：过滤框与刷新按钮走 ImGui 光标流；右对齐说明在按钮画完后
     * 用同一行的光标推进——ImGui 行内布局无原生右对齐，行首记下
     * 行宽，末端 SameLine + SetCursorPosX 手工定位（Parsec 式顶栏
     * 的标准做法）。 */
    float rowRight = 0.0f;
    {
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(ICON_FA_MAGNIFYING_GLASS);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(280.0f);
        ImGui::InputTextWithHint("##logfilter", "按进程过滤——查看指定软件在访问哪些文件夹……",
                                 g_ls.filter, sizeof(g_ls.filter));
        ImGui::SameLine();
        rowRight = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

        /* 刷新按钮：悬停过渡 + 点击后旋转指示的微动效（issue 原文
         * 「刷新按钮带微动效」）——点击触发 spinPhase 从 1 衰减到 0，
         * 小圆点绕满一周，不做生硬跳变（基线第 3 条）。 */
        bool busy = g_ls.spinPhase > 0.02f;
        ImVec2 pos = ImGui::GetCursorScreenPos();
        float width = 110.0f;
        ImVec2 size(width, ImGui::GetTextLineHeight() + RsTheme::Metrics::FramePaddingY * 2.0f);

        ImGui::InvisibleButton("##refreshlogs", size);
        bool clicked = ImGui::IsItemClicked();
        bool hovered = ImGui::IsItemHovered();
        bool held    = ImGui::IsItemActive();

        float target = held ? 1.0f : (hovered ? 0.6f : 0.0f);
        g_ls.refreshAnim = RsDraw::Toward(g_ls.refreshAnim, target,
                                          RsTheme::Motion::HoverFade, dt);
        float t = g_ls.refreshAnim;

        if (clicked)
        {
            StartReload();
            g_ls.spinPhase = 1.0f; /* 旋转进程满格，向下衰减 */
        }
        if (g_ls.spinPhase > 0.0f)
            g_ls.spinPhase = RsDraw::Toward(g_ls.spinPhase, 0.0f, 0.28f, dt);

        ImVec4 base = RsTheme::Color::FrameBg;
        ImVec4 glow = RsTheme::Color::Accent;
        float mixv = t * 0.8f;
        ImVec4 fill(
            base.x + (glow.x - base.x) * mixv,
            base.y + (glow.y - base.y) * mixv,
            base.z + (glow.z - base.z) * mixv,
            base.w + (0.55f - base.w) * t);
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 pmax(pos.x + size.x, pos.y + size.y);
        dl->AddRectFilled(pos, pmax, ImGui::ColorConvertFloat4ToU32(fill),
                          RsTheme::Rounding::Frame);
        if (t > 0.02f)
        {
            ImVec4 edge(RsTheme::Color::Accent.x, RsTheme::Color::Accent.y,
                        RsTheme::Color::Accent.z, 0.15f + 0.35f * t);
            dl->AddRect(pos, pmax, ImGui::ColorConvertFloat4ToU32(edge),
                        RsTheme::Rounding::Frame, 1.0f);
        }

        /* 旋转指示：ImDrawList 无旋转文本原语（字形是贴图四边形、
         * 无逐字形矩阵接口），实装取「图标旁一颗随角度绕行的小圆点」
         * ——点击后圆点绕满一周即停，明确表示「刷新动作已发生」，
         * 微动效语义到位而不伪造旋转文本（v1 成文取舍）。 */
        const char* caption = ICON_FA_ROTATE "  刷新";
        ImVec2 ts = ImGui::CalcTextSize(caption);
        ImVec2 tp(pos.x + (size.x - ts.x) * 0.5f,
                  pos.y + (size.y - ts.y) * 0.5f);
        dl->AddText(tp, ImGui::ColorConvertFloat4ToU32(RsTheme::Color::Text), caption);
        if (busy)
        {
            float angle = (1.0f - g_ls.spinPhase) * 6.2831853f;
            ImVec2 center(tp.x - 10.0f, pos.y + size.y * 0.5f);
            ImVec2 arcPos(center.x + cosf(angle) * 4.5f,
                          center.y + sinf(angle) * 4.5f);
            dl->AddCircleFilled(arcPos, 2.2f,
                                ImGui::ColorConvertFloat4ToU32(RsTheme::Color::Accent), 0);
        }

        /* 行数说明右对齐（同一行，行宽在过滤框后已记） */
        char cnt[96];
        if (!g_ls.snapshot.rows.empty())
            std::snprintf(cnt, sizeof(cnt), "最近 %u 条（serial 最新 %llu）",
                          (unsigned)g_ls.snapshot.rows.size(),
                          (unsigned long long)g_ls.snapshot.rows.back().serial);
        else
            std::snprintf(cnt, sizeof(cnt), "最近 0 条");
        float cw = ImGui::CalcTextSize(cnt).x;
        ImGui::SameLine();
        float targetX = rowRight - cw - ImGui::GetStyle().WindowPadding.x;
        if (targetX > ImGui::GetCursorPosX())
            ImGui::SetCursorPosX(targetX);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(cnt);
        ImGui::PopStyleColor();
    }

    if (g_ls.lastError[0] != '\0')
    {
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
        ImGui::TextUnformatted(g_ls.lastError);
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();

    /* ---- 日志表：时间/类别/操作/动作/进程/目标（issue 原文列序）---- */
    {
        ImVec2 tableMin = ImGui::GetCursorScreenPos();
        ImVec2 avail = ImGui::GetContentRegionAvail();
        float tableH = avail.y - 4.0f;
        if (tableH < 120.0f) tableH = 120.0f;
        RsDraw::Card(ImGui::GetWindowDrawList(), tableMin,
                     ImVec2(tableMin.x + avail.x, tableMin.y + tableH));

        ImGuiTableFlags tflags =
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##logstable", 6, tflags,
                              ImVec2(avail.x - 8.0f, tableH - 12.0f)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("时间", ImGuiTableColumnFlags_WidthFixed, 118.0f);
            ImGui::TableSetupColumn("类别", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("操作", ImGuiTableColumnFlags_WidthFixed, 52.0f);
            ImGui::TableSetupColumn("动作", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("进程", ImGuiTableColumnFlags_WidthStretch, 2.0f);
            ImGui::TableSetupColumn("目标", ImGuiTableColumnFlags_WidthStretch, 2.4f);
            ImGui::TableHeadersRow();

            /* 最新在前：snapshot 是「最近 n 条」按 serial 升序（服务端
             * 环次序），翻转为降序呈现——人的阅读习惯是最新在顶。 */
            for (size_t ri = g_ls.snapshot.rows.size(); ri-- > 0; )
            {
                const GuiPipe::LogRow& row = g_ls.snapshot.rows[ri];
                if (!ContainsCaseInsensitive(row.process.c_str(), g_ls.filter))
                    continue;

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char timeStr[32];
                FormatTime(row.time, timeStr, sizeof(timeStr));
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                ImGui::TextUnformatted(timeStr);
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                if (row.kind == RS_KIND_NET)
                {
                    ImGui::TextUnformatted(ICON_FA_GLOBE " 网络");
                }
                else
                {
                    ImGui::TextUnformatted(ICON_FA_FOLDER_OPEN " 文件");
                }

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(OpLabel(row.kind, row.op));

                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, ActionColor(row.action));
                ImGui::TextUnformatted(ActionLabel(row.action));
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.process.c_str());
                if (ImGui::IsItemHovered() && row.process.size() > 36)
                    ImGui::SetTooltip("%s", row.process.c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.target.c_str());
                if (ImGui::IsItemHovered() && row.target.size() > 36)
                    ImGui::SetTooltip("%s", row.target.c_str());
            }

            if (g_ls.snapshot.rows.empty())
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                if (g_ls.snapshot.ok)
                    ImGui::TextUnformatted("（环内暂无日志——驱动访问事件会出现在这里）");
                else
                    ImGui::TextUnformatted("（日志拉取失败——服务未起跑？）");
                ImGui::PopStyleColor();
            }
            ImGui::EndTable();
        }
    }
}
