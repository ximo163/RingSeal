/*
 * GuiClip.cpp — 剪贴板查看面双子窗（issue #40）：底栏两处「〔未实现〕」
 * 注记的真入口落点。
 *
 *   1. 访问记录子窗（CLIP_LOG 词条）：时间/类型/进程/pid 四列——写入者
 *      行（writer：谁在写剪贴板，「哪些软件在偷摸访问剪贴板」的 v1 查看
 *      面）与 Ctrl+V 行（ctrlv：用户按键放行粘贴 → 目标进程）同表呈现，
 *      类型列图标分流。
 *   2. 内建剪贴板子窗（CLIP_VIEW 词条）：槽位序/时间/写入者三列——
 *      服务侧 8 槽环形的元信息查看面；文本本体不上桌（契约：内容不出
 *      服务进程边界），窗内如实说明。
 *
 * 拉取节奏：开窗拉一次 + 手动刷新（与日志页同节奏——剪贴板查看是人
 * 驱动动作，自动刷会打乱滚动阅读）。拉取走 GuiPipe 异步面（issue #36
 * 格局）：两窗各占一条在飞位，UI 帧内只消费已到数据。无数据如实空态、
 * 不放假控件（验收基线）。
 *
 * 开关窗语义：showLog/showView 的开合状态归调用方（GuiMain）持有，
 * 本模块经 GuiClip::RenderWindows 的 bool* 直传 ImGui 的 p_open——
 * 点 X 关窗即写回 false，与关于页同一惯例。快照在关窗时复位
 * （loaded=false），下次开窗重新拉取——剪贴板数据是活面，陈旧
 * 快照不如空白首拉。
 *
 * 风格纪律：颜色/圆角/间距只认 RsTheme 常量；按钮反馈经 RsDraw 插值；
 * 图标 FontAwesome——与规则/日志页同一基线。
 */

#include "GuiPipe.h"

#include <cstdio>
#include <cstring>
#include <ctime>

#include "imgui.h"

#include "../third_party/fontawesome/IconsFontAwesome6.h"

#include "../ui-base/RsTheme.h"
#include "../ui-base/RsDraw.h"

extern "C" {
#include "RsProto.h"
}

namespace
{
    constexpr unsigned kFetchCount = 200u; /* 与日志页同口径（上限 256 内） */

    struct ClipLogWinState
    {
        bool       loaded = false;
        GuiPipe::ClipLogResult snapshot;
        char       lastError[256] = "";
        float      refreshAnim = 0.0f;
        GuiPipe::PendingResult fetchPend;
        bool                   fetchInFlight = false;
    };

    struct ClipViewWinState
    {
        bool       loaded = false;
        GuiPipe::ClipViewResult snapshot;
        char       lastError[256] = "";
        float      refreshAnim = 0.0f;
        GuiPipe::PendingResult fetchPend;
        bool                   fetchInFlight = false;
    };

    ClipLogWinState  g_cl;
    ClipViewWinState g_cv;

    /* epoch 秒 → "MM-DD HH:MM:SS"（本地时间）。0 显示 "—"——与日志页同
     * 口径：假时间比缺席更糟糕。 */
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
        struct tm* p = localtime(&t);
        if (p == NULL)
        {
            std::snprintf(out, cap, "—");
            return;
        }
        std::snprintf(out, cap, "%02d-%02d %02d:%02d:%02d",
                      p->tm_mon + 1, p->tm_mday,
                      p->tm_hour, p->tm_min, p->tm_sec);
    }

    /* 小工具按钮（与规则页 ToolButton 同款手法）：返回 true=本帧点击。
     * 不走 ImGui::Button 默认肤——ButtonActive 默认亮蓝在基线禁用面。 */
    bool SmallToolButton(const char* id, const char* caption, float* anim,
                         float width, float dt, bool enabled)
    {
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImVec2 ts  = ImGui::CalcTextSize(caption);
        ImVec2 size(width, ts.y + RsTheme::Metrics::FramePaddingY * 2.0f);

        if (!enabled)
            ImGui::BeginDisabled(true);
        ImGui::InvisibleButton(id, size);
        bool clicked = enabled && ImGui::IsItemClicked();
        bool hovered = enabled && ImGui::IsItemHovered();
        bool held    = enabled && ImGui::IsItemActive();
        if (!enabled)
            ImGui::EndDisabled();

        float target = held ? 1.0f : (hovered ? 0.6f : 0.0f);
        *anim = RsDraw::Toward(*anim, target, RsTheme::Motion::HoverFade, dt);
        float t = *anim;

        ImVec4 base = RsTheme::Color::FrameBg;
        ImVec4 glow = RsTheme::Color::Accent;
        float mixv = t * 0.8f;
        ImVec4 fill(
            base.x + (glow.x - base.x) * mixv,
            base.y + (glow.y - base.y) * mixv,
            base.z + (glow.z - base.z) * mixv,
            base.w + (0.55f - base.w) * t);
        if (!enabled)
            fill.w *= 0.5f;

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
        ImVec4 textCol = enabled ? RsTheme::Color::Text : RsTheme::Color::TextDisabled;
        ImVec2 tp(pos.x + (size.x - ts.x) * 0.5f,
                  pos.y + (size.y - ts.y) * 0.5f);
        dl->AddText(tp, ImGui::ColorConvertFloat4ToU32(textCol), caption);
        return clicked;
    }

    /* ---- 访问记录子窗（CLIP_LOG）-------------------------------------- */

    void StartClipLogReload()
    {
        if (g_cl.fetchInFlight)
            return;
        GuiPipe::PendingResult p = GuiPipe::SubmitFetchClipLog(kFetchCount);
        if (p.slot >= 0 || p.slot == -2)
        {
            g_cl.fetchPend = p;
            g_cl.fetchInFlight = true;
        }
    }

    /* 在飞拉取的完成消费。**与窗口开解耦**：槽位须取走才还（Take 含
     * 还槽），关窗期间完成的请求若不消费，槽永久占死——本函数每帧
     * 必跑（RenderWindows 无条件调用），开窗时结果落快照、关窗时
     * 取走即弃（下次开窗空白首拉，陈旧数据不上桌）。返回 true 表示
     * 本帧消费了一笔。 */
    bool ConsumeClipLogFetch(bool windowOpen)
    {
        if (!g_cl.fetchInFlight || !GuiPipe::PollReady(g_cl.fetchPend))
            return false;
        GuiPipe::ClipLogResult r = GuiPipe::TakeClipLog(g_cl.fetchPend);
        g_cl.fetchInFlight = false;
        if (!windowOpen)
            return true; /* 关窗期完成：还槽即弃—— reopened 后重拉 */
        g_cl.snapshot = std::move(r);
        g_cl.loaded = true;
        if (!g_cl.snapshot.ok)
        {
            std::snprintf(g_cl.lastError, sizeof(g_cl.lastError),
                          "拉取失败：%s", g_cl.snapshot.error.c_str());
        }
        else
        {
            g_cl.lastError[0] = '\0';
        }
        return true;
    }

    /* open 为 ImGui p_open 语义：点 X 时 Begin 写回 false——关窗当帧
     * 生效，快照复位留给下次开窗首拉。 */
    void RenderClipLogWindow(bool* open, float dt)
    {
        ImGui::SetNextWindowSize(ImVec2(640, 420), ImGuiCond_Appearing);
        if (!ImGui::Begin("剪贴板访问记录##cliplogwin", open,
                          ImGuiWindowFlags_NoCollapse))
        {
            /* 折叠帧：早退不渲染内容。关窗的快照复位由上层沿检测负责
             * （RenderWindows 头注）——子窗关后不再被调用，自己看不到
             * 「已关」这回事。 */
            ImGui::End();
            return;
        }

        if (!g_cl.loaded && !g_cl.fetchInFlight)
            StartClipLogReload();

        /* 工具行：说明 + 刷新 */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted("写入者＝剪贴板写入方；Ctrl+V＝用户按键放行粘贴（目标进程）");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (SmallToolButton("##cliplogrefresh", ICON_FA_ROTATE "  刷新",
                            &g_cl.refreshAnim, 100.0f, dt, !g_cl.fetchInFlight))
            StartClipLogReload();

        if (g_cl.lastError[0] != '\0')
        {
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
            ImGui::TextUnformatted(g_cl.lastError);
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();

        /* 表：时间/类型/进程/pid */
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImGuiTableFlags tflags =
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##cliplogtable", 4, tflags,
                              ImVec2(avail.x, avail.y - 4.0f)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("时间", ImGuiTableColumnFlags_WidthFixed, 118.0f);
            ImGui::TableSetupColumn("类型", ImGuiTableColumnFlags_WidthFixed, 92.0f);
            ImGui::TableSetupColumn("进程", ImGuiTableColumnFlags_WidthStretch, 2.6f);
            ImGui::TableSetupColumn("PID", ImGuiTableColumnFlags_WidthFixed, 72.0f);
            ImGui::TableHeadersRow();

            /* 最新在前：快照升序（服务环次序）翻转呈现——与日志页同习惯 */
            for (size_t ri = g_cl.snapshot.rows.size(); ri-- > 0; )
            {
                const GuiPipe::ClipLogRow& row = g_cl.snapshot.rows[ri];

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char timeStr[32];
                FormatTime(row.time, timeStr, sizeof(timeStr));
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                ImGui::TextUnformatted(timeStr);
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                if (row.isCtrlV)
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Accent);
                    ImGui::TextUnformatted(ICON_FA_KEYBOARD " Ctrl+V");
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("用户按键放行粘贴——进程列是粘贴目标");
                }
                else
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Warning);
                    ImGui::TextUnformatted(ICON_FA_PEN " 写入者");
                    ImGui::PopStyleColor();
                    if (ImGui::IsItemHovered())
                        ImGui::SetTooltip("剪贴板写入方——「哪些软件在偷摸访问剪贴板」的 v1 口径");
                }

                ImGui::TableNextColumn();
                if (row.process.empty())
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDisabled);
                    ImGui::TextUnformatted("（不可考）");
                    ImGui::PopStyleColor();
                }
                else
                {
                    ImGui::TextUnformatted(row.process.c_str());
                    if (ImGui::IsItemHovered() && row.process.size() > 36)
                        ImGui::SetTooltip("%s", row.process.c_str());
                }

                ImGui::TableNextColumn();
                char pidStr[24];
                if (row.pid != 0)
                    std::snprintf(pidStr, sizeof(pidStr), "%lu", (unsigned long)row.pid);
                else
                    std::snprintf(pidStr, sizeof(pidStr), "—");
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                ImGui::TextUnformatted(pidStr);
                ImGui::PopStyleColor();
            }

            if (g_cl.snapshot.rows.empty())
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                if (g_cl.fetchInFlight)
                    ImGui::TextUnformatted("（拉取中……）");
                else if (g_cl.snapshot.ok)
                    ImGui::TextUnformatted("（暂无记录——剪贴板写入与 Ctrl+V 事件会出现在这里）");
                else
                    ImGui::TextUnformatted("（拉取失败——服务未起跑？）");
                ImGui::PopStyleColor();
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }

    /* ---- 内建剪贴板子窗（CLIP_VIEW）------------------------------------ */

    void StartClipViewReload()
    {
        if (g_cv.fetchInFlight)
            return;
        GuiPipe::PendingResult p = GuiPipe::SubmitFetchClipView();
        if (p.slot >= 0 || p.slot == -2)
        {
            g_cv.fetchPend = p;
            g_cv.fetchInFlight = true;
        }
    }

    /* 在飞拉取的完成消费——与 CLIP_LOG 同格局（消费与开窗解耦，关窗
     * 期完成的取走即弃，槽位不死占）。 */
    bool ConsumeClipViewFetch(bool windowOpen)
    {
        if (!g_cv.fetchInFlight || !GuiPipe::PollReady(g_cv.fetchPend))
            return false;
        GuiPipe::ClipViewResult r = GuiPipe::TakeClipView(g_cv.fetchPend);
        g_cv.fetchInFlight = false;
        if (!windowOpen)
            return true;
        g_cv.snapshot = std::move(r);
        g_cv.loaded = true;
        if (!g_cv.snapshot.ok)
        {
            std::snprintf(g_cv.lastError, sizeof(g_cv.lastError),
                          "拉取失败：%s", g_cv.snapshot.error.c_str());
        }
        else
        {
            g_cv.lastError[0] = '\0';
        }
        return true;
    }

    void RenderClipViewWindow(bool* open, float dt)
    {
        ImGui::SetNextWindowSize(ImVec2(600, 380), ImGuiCond_Appearing);
        if (!ImGui::Begin("内建剪贴板##clipviewwin", open,
                          ImGuiWindowFlags_NoCollapse))
        {
            ImGui::End();
            return;
        }

        if (!g_cv.loaded && !g_cv.fetchInFlight)
            StartClipViewReload();

        /* 工具行：说明 + 刷新。文本本体不上桌是契约明定（内容不出服务
         * 进程边界）——窗内如实说明，不装「能看内容」的样子（验收基线）。 */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted("8 槽环形 · 只显示元信息（谁、何时）——内容不出服务进程");
        ImGui::PopStyleColor();
        ImGui::SameLine();
        if (SmallToolButton("##clipviewrefresh", ICON_FA_ROTATE "  刷新",
                            &g_cv.refreshAnim, 100.0f, dt, !g_cv.fetchInFlight))
            StartClipViewReload();

        if (g_cv.lastError[0] != '\0')
        {
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
            ImGui::TextUnformatted(g_cv.lastError);
            ImGui::PopStyleColor();
        }

        ImGui::Spacing();

        /* 表：槽位/时间/写入者 */
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImGuiTableFlags tflags =
            ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_RowBg |
            ImGuiTableFlags_Resizable | ImGuiTableFlags_ScrollY |
            ImGuiTableFlags_SizingStretchProp;
        if (ImGui::BeginTable("##clipviewtable", 3, tflags,
                              ImVec2(avail.x, avail.y - 4.0f)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("槽位", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("时间", ImGuiTableColumnFlags_WidthFixed, 128.0f);
            ImGui::TableSetupColumn("写入者进程", ImGuiTableColumnFlags_WidthStretch, 2.6f);
            ImGui::TableHeadersRow();

            /* 最新在前：槽位序位 0 是最老——翻转呈现，最新（最大序位）在顶 */
            for (size_t ri = g_cv.snapshot.rows.size(); ri-- > 0; )
            {
                const GuiPipe::ClipViewRow& row = g_cv.snapshot.rows[ri];

                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                char idxStr[16];
                std::snprintf(idxStr, sizeof(idxStr), "%lu", (unsigned long)row.idx);
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                ImGui::TextUnformatted(idxStr);
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                char timeStr[32];
                FormatTime(row.time, timeStr, sizeof(timeStr));
                ImGui::TextUnformatted(timeStr);

                ImGui::TableNextColumn();
                if (row.writer.empty())
                {
                    ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDisabled);
                    ImGui::TextUnformatted("（不可考）");
                    ImGui::PopStyleColor();
                }
                else
                {
                    ImGui::TextUnformatted(row.writer.c_str());
                    if (ImGui::IsItemHovered() && row.writer.size() > 36)
                        ImGui::SetTooltip("%s", row.writer.c_str());
                }
            }

            if (g_cv.snapshot.rows.empty())
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                if (g_cv.fetchInFlight)
                    ImGui::TextUnformatted("（拉取中……）");
                else if (g_cv.snapshot.ok)
                    ImGui::TextUnformatted("（槽位空——接管开启后复制的文本会出现在这里）");
                else
                    ImGui::TextUnformatted("（拉取失败——服务未起跑？）");
                ImGui::PopStyleColor();
            }
            ImGui::EndTable();
        }
        ImGui::End();
    }
}

void GuiClip::InvalidateWindows()
{
    g_cl.loaded = false;
    g_cv.loaded = false;
}

void GuiClip::RenderWindows(bool* showLog, bool* showView)
{
    ImGuiIO& io = ImGui::GetIO();
    float dt = io.DeltaTime;
    /* 关窗沿检测（开→关）：快照复位——下次开窗重新拉取。剪贴板数据
     * 是活面，陈旧快照不如空白首拉；沿检测在本层而不在子窗内（子窗
     * 关后不再被调用，自己看不到「已关」这回事）。 */
    static bool prevLogOpen = false;
    static bool prevViewOpen = false;

    bool logOpen  = (showLog  != NULL && *showLog);
    bool viewOpen = (showView != NULL && *showView);

    if (prevLogOpen && !logOpen)
        g_cl.loaded = false;
    if (prevViewOpen && !viewOpen)
        g_cv.loaded = false;
    prevLogOpen  = logOpen;
    prevViewOpen = viewOpen;

    /* 完成消费每帧必跑（与开窗解耦）：槽位取走才还——关窗期间完成的
     * 请求不消费会永久占死槽位（Consume 头注成文）。 */
    ConsumeClipLogFetch(logOpen);
    ConsumeClipViewFetch(viewOpen);

    if (logOpen)
        RenderClipLogWindow(showLog, dt);
    if (viewOpen)
        RenderClipViewWindow(showView, dt);
}
