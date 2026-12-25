/*
 * GuiMain.cpp — RingSealGui.exe 入口与主界面编排（issue #10）。
 *
 * 布局形态（issue 原文「单窗三区」）：
 *   顶栏 —— 服务/驱动连接状态灯（FontAwesome 圆点 + 语义色）+ 统计四数
 *           （fileAsks/fileBlocked/netAsks/netBlocked）；
 *   主区 —— 规则表与日志视图双页（页签切换，DeltaTime 淡入淡出过渡，
 *           基线第 3 条）；
 *   底栏 —— 剪贴板接管开关（RsDraw::Toggle 平滑开关）+ 状态显示 +
 *           关于页入口（FontAwesome CC BY 4.0 署名落地）。
 *
 * 数据节奏：STATUS 心跳 2 秒一拍（顶栏统计的活源）；规则/日志页各自
 * 管理快照（进页拉取 + 手动刷新 + 动作后重拉），不随心跳轮询——
 * 心跳只打 STATUS 一词，毫秒级往返，UI 线程无感。
 *
 * 连接断线面：心跳失败即状态灯转灰/红；规则与日志页在各自拉取失败处
 * 行内展示错误，不弹窗不骚扰——服务起跑前主界面照开是正常用法
 * （用户可能就是用主界面来看「服务没跑」这件事的）。
 *
 * 「每个可见控件都有真实动作；未实现面显示『未实现』」（验收基线）：
 * 本窗内全部控件都有真动作；底栏如实的两处未实现注记——「内建剪贴板
 * 查看」与「剪贴板访问记录」（服务单 #6 的能力面在服务端已成，UI 管
 * 道契约尚无对应词条）按未实现样式呈现，不放假开关。
 */

#include <windows.h>

#include <cstdio>
#include <cstring>

#include "imgui.h"

#include "../third_party/fontawesome/IconsFontAwesome6.h"

#include "../ui-base/RsApp.h"
#include "../ui-base/RsTheme.h"
#include "../ui-base/RsDraw.h"

#include "GuiPipe.h"

extern "C" {
#include "RsProto.h"
}

namespace
{
    constexpr int kWndW = 1024;
    constexpr int kWndH = 680;

    /* STATUS 心跳节拍（秒）：顶栏统计的活源。在线 2 秒一拍够「活着」
     * 的观感；离线时放缓到 8 秒——离线心跳的 Connect 退避窗口最长 2 秒
     * （同步阻塞 UI 线程），节拍短了界面会持续顿挫；服务起跑后到下一
     * 拍最多 8 秒才上线，用户可点刷新/翻页触发即时重拉补偿（规则与
     * 日志页的拉取动作本身就是连接尝试，一拍即活）。 */
    constexpr float kHeartbeatSec       = 2.0f;
    constexpr float kHeartbeatOfflineSec = 8.0f;

    enum Page
    {
        PageRules = 0,
        PageLogs  = 1,
    };

    struct GuiState
    {
        /* ---- 顶栏 ---- */
        GuiPipe::StatusResult status;
        float    heartbeat = 0.0f;    /* 距下一拍的余额（秒） */
        bool     statusOnce = false;  /* 首拍是否已发（起跑即拉一次） */

        /* ---- 页签 ---- */
        Page     page = PageRules;
        float    pageFade = 1.0f;     /* 当前页淡入进度 0..1 */
        float    tabAnim[2] = { 0.0f, 0.0f }; /* 页签悬停/选中过渡 */

        /* ---- 底栏剪贴板 ---- */
        int      clipOn = -1;         /* -1 未知 / 0 关 / 1 开（心跳捎带查） */
        float    clipAnim = 0.0f;     /* Toggle 的过渡态（RsDraw 驱动） */
        char     clipError[200] = "";
        bool     showAbout = false;

        float    windowFade = 0.0f;   /* 整窗起跑淡入 */
    };

    GuiState g_ui;

    /* 状态灯：圆点（FontAwesome 实心圆）+ 语义色 + 文案。
     * 颜色由调用方按三态算好传入（在线绿/警示黄/离线红或灰）。 */
    void StatusLight(const char* label, const ImVec4& color)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextUnformatted(ICON_FA_CIRCLE);
        ImGui::PopStyleColor();
        ImGui::SameLine(0.0f, 5.0f);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(label);
        ImGui::PopStyleColor();
    }

    /* 统计数：大数字 + 小标签的竖排小组件（Parsec 式顶栏统计）。 */
    void StatBlock(const char* label, RS_U64 value, const ImVec4& tint, float alpha)
    {
        char num[32];
        std::snprintf(num, sizeof(num), "%llu", (unsigned long long)value);
        ImGui::BeginGroup();
        {
            ImVec4 c = tint;
            c.w *= alpha;
            ImGui::PushStyleColor(ImGuiCol_Text, c);
            ImGui::TextUnformatted(num);
            ImGui::PopStyleColor();
        }
        {
            ImVec4 c = RsTheme::Color::TextDim;
            c.w *= alpha;
            ImGui::PushStyleColor(ImGuiCol_Text, c);
            ImGui::TextUnformatted(label);
            ImGui::PopStyleColor();
        }
        ImGui::EndGroup();
    }

    /* 页签按钮：自绘（不走 ImGui::Button 默认肤——默认 ButtonActive
     * 亮蓝在基线禁用面）。选中态 Accent 底光 + 底部 2px 强调条，
     * 悬停过渡 RsDraw 插值。返回 true = 本帧被点。 */
    bool TabButton(const char* id, const char* caption, bool active, float* anim, float dt)
    {
        ImVec2 ts = ImGui::CalcTextSize(caption);
        float w = ts.x + RsTheme::Metrics::FramePaddingX * 4.0f;
        float h = ts.y + RsTheme::Metrics::FramePaddingY * 2.5f;
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImVec2 size(w, h);

        ImGui::InvisibleButton(id, size);
        bool clicked = ImGui::IsItemClicked();
        bool hovered = ImGui::IsItemHovered();

        float target = active ? 1.0f : (hovered ? 0.55f : 0.0f);
        *anim = RsDraw::Toward(*anim, target, RsTheme::Motion::PageSwitch, dt);
        float t = *anim;

        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 pmax(pos.x + size.x, pos.y + size.y);

        /* 底光：hover 淡 FrameBgHover，active 到 AccentDim */
        ImVec4 fill = RsTheme::Color::FrameBgHover;
        ImVec4 act  = RsTheme::Color::AccentDim;
        ImVec4 col(
            fill.x + (act.x - fill.x) * t,
            fill.y + (act.y - fill.y) * t,
            fill.z + (act.z - fill.z) * t,
            (fill.w + (act.w - fill.w) * t) * t);
        if (t > 0.02f)
            dl->AddRectFilled(pos, pmax, ImGui::ColorConvertFloat4ToU32(col),
                              RsTheme::Rounding::Frame);

        /* 底部强调条：active 时 2px Accent（随 t 淡入） */
        if (t > 0.02f)
        {
            ImVec4 bar = RsTheme::Color::Accent;
            bar.w *= t;
            dl->AddRectFilled(ImVec2(pos.x + 6.0f, pmax.y - 2.5f),
                              ImVec2(pmax.x - 6.0f, pmax.y - 0.5f),
                              ImGui::ColorConvertFloat4ToU32(bar), 1.0f);
        }

        ImVec4 textCol = active ? RsTheme::Color::Text : RsTheme::Color::TextDim;
        ImVec2 tp(pos.x + (size.x - ts.x) * 0.5f,
                  pos.y + (size.y - ts.y) * 0.5f - 1.0f);
        dl->AddText(tp, ImGui::ColorConvertFloat4ToU32(textCol), caption);
        return clicked;
    }

    /* 关于页：FontAwesome 署名（CC BY 4.0，issue 明定落地归本单）+
     * 版本与组件面。 */
    void RenderAbout()
    {
        ImGui::SetNextWindowSize(ImVec2(430, 0), ImGuiCond_Appearing);
        bool open = g_ui.showAbout;
        if (!ImGui::Begin("关于 RingSeal##guiabout", &open,
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize))
        {
            ImGui::End();
            return;
        }
        if (!open)
            g_ui.showAbout = false;

        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Accent);
        ImGui::TextUnformatted(ICON_FA_SHIELD "  RingSeal 主界面");
        ImGui::PopStyleColor();
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted("Windows 内核级权限管控工具 · v1 骨架");
        ImGui::PopStyleColor();
        ImGui::Spacing();

        ImGui::TextUnformatted("界面层：Dear ImGui（DX11）");
        ImGui::TextUnformatted("字体光栅化：FreeType");
        ImGui::Spacing();

        ImGui::TextUnformatted("图标：Font Awesome Free（CC BY 4.0）");
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted("https://fontawesome.com — Icons: CC BY 4.0, Fonts: SIL OFL 1.1");
        ImGui::PopStyleColor();
        ImGui::Spacing();

        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted("署名原件见 third_party/fontawesome/LICENSE.txt");
        ImGui::PopStyleColor();

        ImGui::End();
    }

    /* ---- 顶栏渲染 ---- */
    void RenderTopBar(float width)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 barMin = ImGui::GetCursorScreenPos();
        float barH = 64.0f;

        /* 卡片底（三区同构：分区即卡片——issue 原文「卡片化分区」） */
        RsDraw::Card(dl, barMin, ImVec2(barMin.x + width, barMin.y + barH));

        float padX = RsTheme::Metrics::WindowPaddingX;
        ImVec2 inner(barMin.x + padX, barMin.y + 10.0f);
        ImGui::SetCursorScreenPos(inner);

        /* 状态灯组 */
        bool svcUp = g_ui.status.ok;
        bool drvUp = svcUp && g_ui.status.driverConnected;
        ImGui::BeginGroup();
        {
            ImVec4 svcCol = svcUp ? RsTheme::Color::Success : RsTheme::Color::Danger;
            StatusLight(svcUp ? "服务在线" : "服务离线", svcCol);
            ImGui::SameLine(0.0f, 18.0f);
            ImVec4 drvCol = drvUp ? RsTheme::Color::Success
                        : svcUp ? RsTheme::Color::Warning
                                : RsTheme::Color::TextDisabled;
            StatusLight(drvUp ? "驱动已连接" : (svcUp ? "驱动未连接" : "驱动状态未知"), drvCol);
        }
        ImGui::EndGroup();

        /* 统计四数：顶栏右侧横排（issue 原文：fileAsks/fileBlocked/
         * netAsks/netBlocked）。手工定位：卡片内余宽均分四块。 */
        float statW = 108.0f;
        float totalW = statW * 4.0f;
        float startX = barMin.x + width - padX - totalW;
        float statY = inner.y;
        float alpha = svcUp ? 1.0f : 0.38f; /* 离线淡显——数不真实时视觉降级 */

        RS_U64 v[4] = {
            svcUp ? g_ui.status.fileAsks    : 0,
            svcUp ? g_ui.status.fileBlocked : 0,
            svcUp ? g_ui.status.netAsks     : 0,
            svcUp ? g_ui.status.netBlocked  : 0,
        };
        const char* labels[4] = { "文件询问", "文件拦截", "网络询问", "网络拦截" };
        const ImVec4* tints[4] = {
            &RsTheme::Color::Accent, &RsTheme::Color::Danger,
            &RsTheme::Color::Accent, &RsTheme::Color::Danger,
        };
        for (int i = 0; i < 4; ++i)
        {
            ImGui::SetCursorScreenPos(ImVec2(startX + statW * i, statY));
            StatBlock(labels[i], v[i], *tints[i], alpha);
        }

        /* 光标推进到卡片下缘 */
        ImGui::SetCursorScreenPos(ImVec2(barMin.x, barMin.y + barH + RsTheme::Metrics::ItemSpacingY));
    }

    /* ---- 底栏渲染：剪贴板接管开关 + 状态 + 未实现注记 + 关于 ---- */
    void RenderBottomBar(float width, float dt)
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        float barH = 64.0f;
        ImVec2 avail = ImGui::GetContentRegionAvail();
        ImVec2 barMin = ImGui::GetCursorScreenPos();
        /* 底栏钉底：剩余空间比 barH 大时先把光标推下去 */
        if (avail.y > barH + RsTheme::Metrics::ItemSpacingY)
        {
            barMin.y += avail.y - barH - 2.0f;
            ImGui::SetCursorScreenPos(barMin);
        }
        RsDraw::Card(dl, barMin, ImVec2(barMin.x + width, barMin.y + barH));

        float padX = RsTheme::Metrics::WindowPaddingX;
        ImVec2 inner(barMin.x + padX, barMin.y + (barH - 22.0f) * 0.5f);
        ImGui::SetCursorScreenPos(inner);

        /* 接管开关（issue 原文「底栏剪贴板接管开关与状态显示」；
         * 「自定义平滑开关样式照 RsDraw」——RsDraw::Toggle 即其载体） */
        bool on = (g_ui.clipOn == 1);
        bool unknown = (g_ui.clipOn < 0);

        if (unknown)
            ImGui::BeginDisabled(true);
        if (RsDraw::Toggle(dl, inner, ImVec2(0, 0), on, &g_ui.clipAnim, "##cliptoggle"))
        {
            GuiPipe::SimpleResult r = GuiPipe::SetClip(!on);
            if (r.ok)
            {
                g_ui.clipOn = !on ? 1 : 0;
                g_ui.clipError[0] = '\0';
            }
            else
            {
                std::snprintf(g_ui.clipError, sizeof(g_ui.clipError),
                              "开关失败：%s", r.error.c_str());
            }
        }
        if (unknown)
            ImGui::EndDisabled();

        /* 状态文案与未实现注记 */
        ImVec2 textPos(inner.x + 52.0f, inner.y + 1.0f);
        ImGui::SetCursorScreenPos(textPos);
        if (unknown)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDisabled);
            ImGui::TextUnformatted(ICON_FA_CLIPBOARD "  剪贴板接管：状态未知（服务离线）");
            ImGui::PopStyleColor();
        }
        else
        {
            ImVec4 c = on ? RsTheme::Color::Success : RsTheme::Color::TextDim;
            ImGui::PushStyleColor(ImGuiCol_Text, c);
            ImGui::TextUnformatted(on ? ICON_FA_CLIPBOARD "  剪贴板接管：已开启"
                                      : ICON_FA_CLIPBOARD "  剪贴板接管：已关闭");
            ImGui::PopStyleColor();
        }
        ImGui::SameLine(0.0f, 16.0f);

        /* 未实现面（验收基线：未实现显示「未实现」状态样式，不放假开关）：
         * 内建剪贴板查看与剪贴板访问记录——服务端能力面已在（#6），
         * UI 管道契约无对应词条，UI 侧到不了。文本禁用色 + 「未实现」章。 */
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDisabled);
        ImGui::TextUnformatted(ICON_FA_CLIPBOARD_LIST "  内建剪贴板查看〔未实现〕");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("服务端能力已在（剪贴板单 #6），UI 管道契约尚无查看词条——\n待契约立项后落地，不是假开关。");
        ImGui::SameLine(0.0f, 12.0f);
        ImGui::TextUnformatted(ICON_FA_CLOCK_ROTATE_LEFT "  剪贴板访问记录〔未实现〕");
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("同上：服务端在记，契约无词条，待立项。");
        ImGui::PopStyleColor();

        /* 关于入口右对齐 */
        const char* aboutCap = ICON_FA_CIRCLE_INFO "  关于";
        float aw = ImGui::CalcTextSize(aboutCap).x + 20.0f;
        ImGui::SetCursorScreenPos(ImVec2(barMin.x + width - padX - aw + 4.0f, inner.y - 2.0f));
        static float aboutAnim = 0.0f;
        ImVec2 apos = ImGui::GetCursorScreenPos();
        ImVec2 asz(aw, 26.0f);
        ImGui::InvisibleButton("##aboutbtn", asz);
        bool aclicked = ImGui::IsItemClicked();
        bool ahover = ImGui::IsItemHovered();
        aboutAnim = RsDraw::Toward(aboutAnim, ahover ? 0.6f : 0.0f,
                                   RsTheme::Motion::HoverFade, dt);
        if (aboutAnim > 0.02f)
        {
            ImVec4 f = RsTheme::Color::FrameBgHover;
            f.w *= aboutAnim;
            dl->AddRectFilled(apos, ImVec2(apos.x + asz.x, apos.y + asz.y),
                              ImGui::ColorConvertFloat4ToU32(f), RsTheme::Rounding::Frame);
        }
        ImVec2 ats = ImGui::CalcTextSize(aboutCap);
        dl->AddText(ImVec2(apos.x + (asz.x - ats.x) * 0.5f, apos.y + (asz.y - ats.y) * 0.5f),
                    ImGui::ColorConvertFloat4ToU32(RsTheme::Color::TextDim), aboutCap);
        if (aclicked)
            g_ui.showAbout = true;

        /* 开关错误行内展示（底栏第二行——卡片内纵向空间够） */
        if (g_ui.clipError[0] != '\0')
        {
            ImGui::SetCursorScreenPos(ImVec2(inner.x + 52.0f, inner.y + 26.0f));
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
            ImGui::TextUnformatted(g_ui.clipError);
            ImGui::PopStyleColor();
        }
    }

    /* 心跳与首拉编排：每帧推进，到期打 STATUS + 捎带 CLIP status。
     * 编排形：本帧是否发拍由 fireThisFrame 一次判定，CLIP 查询只在
     * 「发拍帧且服务在线」时捎带——心跳节拍与查询节拍同频，状态面
     * 与统计面同源同刻翻新，观感一致。 */
    void TickHeartbeat(float dt)
    {
        bool fireThisFrame = false;
        if (!g_ui.statusOnce)
        {
            fireThisFrame = true;
            g_ui.statusOnce = true;
        }
        else
        {
            g_ui.heartbeat -= dt;
            if (g_ui.heartbeat <= 0.0f)
                fireThisFrame = true;
        }

        if (fireThisFrame)
        {
            bool wasUp = g_ui.status.ok;
            g_ui.status = GuiPipe::FetchStatus();
            g_ui.heartbeat = g_ui.status.ok ? kHeartbeatSec : kHeartbeatOfflineSec;

            /* 上线沿（offline→online）：规则/日志页重拉——服务起跑后
             * 用户无需手动点刷新即见数据。下线沿不主动失效（数据留底，
             * 行内错误区已告之离线；粗暴清空反而丢上下文）。 */
            if (!wasUp && g_ui.status.ok)
            {
                GuiRules::Invalidate();
                GuiLogs::Invalidate();
            }

            /* 剪贴板状态捎带查（服务在线才查——离线查询只是徒增
             * 超时等待，而离线本身已由 STATUS 拍呈现） */
            if (g_ui.status.ok)
            {
                GuiPipe::SimpleResult q = GuiPipe::QueryClip();
                g_ui.clipOn = q.ok ? q.clipOn : -1;
            }
            else
            {
                g_ui.clipOn = -1;
            }
        }
    }

    /* 每帧渲染回调（RsApp::Desc::render_frame）。 */
    bool FrameFn(void*)
    {
        ImGuiIO& io = ImGui::GetIO();
        float dt = io.DeltaTime;

        TickHeartbeat(dt);

        /* 整窗起跑淡入（基线第 3 条：不做生硬跳变） */
        g_ui.windowFade = RsDraw::Toward(g_ui.windowFade, 1.0f,
                                         RsTheme::Motion::PageSwitch, dt);

        /* 主 ImGui 窗口铺满客户区（单窗应用的常形） */
        ImGui::SetNextWindowPos(ImVec2(0, 0));
        ImGui::SetNextWindowSize(io.DisplaySize);
        ImGuiWindowFlags wflags = ImGuiWindowFlags_NoDecoration |
                                  ImGuiWindowFlags_NoMove |
                                  ImGuiWindowFlags_NoSavedSettings |
                                  ImGuiWindowFlags_NoBringToFrontOnFocus;
        if (!ImGui::Begin("##ringsealgui", NULL, wflags))
        {
            ImGui::End();
            return true;
        }

        float width = ImGui::GetContentRegionAvail().x;

        /* ---- 顶栏 ---- */
        RenderTopBar(width);

        /* ---- 页签行 ---- */
        {
            ImGui::SetCursorPosX(ImGui::GetCursorPosX() + 2.0f);
            if (TabButton("##tabrules", ICON_FA_LIST "  规则管理", g_ui.page == PageRules,
                          &g_ui.tabAnim[0], dt))
            {
                if (g_ui.page != PageRules)
                {
                    g_ui.page = PageRules;
                    g_ui.pageFade = 0.0f;
                }
            }
            ImGui::SameLine(0.0f, 4.0f);
            if (TabButton("##tablogs", ICON_FA_CLOCK_ROTATE_LEFT "  访问日志", g_ui.page == PageLogs,
                          &g_ui.tabAnim[1], dt))
            {
                if (g_ui.page != PageLogs)
                {
                    g_ui.page = PageLogs;
                    g_ui.pageFade = 0.0f;
                }
            }
        }
        ImGui::Spacing();

        /* ---- 主区（页内容，淡入淡出过渡）---- */
        g_ui.pageFade = RsDraw::Toward(g_ui.pageFade, 1.0f,
                                       RsTheme::Motion::PageSwitch, dt);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha,
                            g_ui.windowFade * (g_ui.pageFade < 1.0f ? g_ui.pageFade : 1.0f));
        {
            bool dirty = false;
            if (g_ui.page == PageRules)
                GuiRules::RenderPage(&dirty);
            else
                GuiLogs::RenderPage();
            if (dirty)
                g_ui.heartbeat = 0.0f; /* 规则变了：下一帧心跳提前，统计立即翻新 */
        }
        ImGui::PopStyleVar();

        /* ---- 底栏 ---- */
        RenderBottomBar(width, dt);

        if (g_ui.showAbout)
            RenderAbout();

        ImGui::End();
        return true;
    }
}

/* 窗口子系统工程：链接器入口 wWinMain */
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                    PWSTR lpCmdLine, int nCmdShow)
{
    (void)hInstance;
    (void)hPrevInstance;
    (void)lpCmdLine;
    (void)nCmdShow;

    /* 单实例（命名互斥体）：主界面是管理面——双开两份各自轮询管道
     * 没意义（服务端一次一个连接，两份互踢）。Local\ 会话域（多会话
     * 并存时各会话一份是正确形态，与弹框同论据）。 */
    HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\RingSealGuiInstance");
    if (mutex == NULL)
        return 2;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        CloseHandle(mutex);
        return 0;
    }

    RsApp::Desc desc = {};
    desc.title        = L"RingSeal 权限管控";
    desc.width        = kWndW;
    desc.height       = kWndH;
    desc.resizable    = true;
    desc.render_frame = &FrameFn;

    int rc = RsApp::Run(desc);
    CloseHandle(mutex);
    return rc;
}
