/*
 * GuiRules.cpp — 规则页：规则表（ImGui 表格）+ 新增子窗口表单 + 删除选中
 * + 进程过滤框（issue #10 功能面）。
 *
 * 风格纪律：颜色/圆角/间距只认 RsTheme 常量（基线第 2 条）；行悬停、
 * 按钮反馈经 RsDraw 插值（基线第 3 条）；图标 FontAwesome（基线第 1 条）。
 * 表格行选中/悬停色走 AccentDim/FrameBgHover 语义位——ImGui 默认亮蓝
 * 高亮不出现在渲染路径（RsTheme::Apply 已全局改写，本文件不再就地写色）。
 *
 * 数据模型：快照制——拉一次 RULES 全量入内存，过滤/排序纯内存操作；
 * 增删成功后重拉（服务端是唯一事实源，本地不做影子编辑）。
 * 拉取节奏：进入页签拉一次；之后由「增删动作」或「手动刷新」触发，
 * 不做周期轮询——规则是用户管理的静态面，心跳刷新 STATUS 就够了。
 */

#include "GuiPipe.h"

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
    struct RulesState
    {
        bool        loaded = false;      /* 首拉是否已发生（Invalidate 复位） */
        GuiPipe::RulesResult snapshot;   /* 最近一次拉取结果 */
        char        filter[256] = "";    /* 进程过滤框（UTF-8，子串忽略大小写） */
        int         selected = -1;       /* 表内选中行（snapshot.rows 下标） */
        float       addBtnAnim = 0.0f;
        float       delBtnAnim = 0.0f;
        float       refreshBtnAnim = 0.0f;

        /* ---- 在飞管道请求（issue #36 异步化）----
         * 拉取/新增/删除各一条在飞位：同类操作在飞期间按钮禁用，
         * 完成帧 Poll 取回结果并按语义落状态。
         * fetchStale：增删在飞期间开始的拉取结果按陈旧处理——管道
         * 线程串行执行，先于增删入队的 RULES 拿到的是增删前的快照，
         * 落地会盖掉更新的状态；完成帧丢弃并补一次重拉。 */
        GuiPipe::PendingResult fetchPend;
        bool                   fetchInFlight = false;
        bool                   fetchStale    = false;
        GuiPipe::PendingResult mutatePend;
        bool                   mutateInFlight = false;
        bool                   mutateWasAdd = false;   /* true=新增 false=删除 */
        bool                   pipesDirtyOut = false;  /* 增删完成帧置位——GuiMain 心跳提前 */

        /* ---- 新增子窗口表单状态 ---- */
        bool showAdd = false;
        int  addKindFile = 1;            /* 1=file 0=net（单选） */
        int  addAction   = 0;            /* 0=allow 1=block 2=ask */
        char addProcess[512] = "";
        char addTarget[512]  = "";
        bool addPrefix   = false;
        bool addWildcard = false;
        char formError[256]  = "";       /* 表单内错误（红字行内展示） */
        char lastError[256]  = "";       /* 最近一次增删的服务端/连接错误 */
        char lastInfo[256]   = "";       /* 最近一次成功提示（绿字，几秒后淡） */
        float infoFade = 0.0f;           /* 成功提示的淡出进程 */
    };

    RulesState g_rs;

    /* 子串匹配（忽略大小写，ASCII 折叠——过滤框语义是粗筛不是精确） */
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

    /* 拉取完成帧的落状态（从在飞位取回结果后调用）：快照换面、选中
     * 复位（行序可能变——旧下标指向别行是误导），错误入红字行。 */
    void ApplyFetchResult(GuiPipe::RulesResult&& r)
    {
        g_rs.snapshot = std::move(r);
        g_rs.loaded = true;
        g_rs.selected = -1;
        if (!g_rs.snapshot.ok)
        {
            std::snprintf(g_rs.lastError, sizeof(g_rs.lastError),
                          "拉取规则失败：%s", g_rs.snapshot.error.c_str());
        }
    }

    /* 发起一次拉取（异步入队；在飞中重复发起是空操作——同一份数据
     * 不需要两条并行查询）。增删在飞期间发起的拉取直接标陈旧：
     * 管道线程扫槽按槽序执行（RULES 槽在增删槽之前），并发在飞时
     * 拉取可能先于增删执行，拿到的是增删前的世界——结果帧丢弃重拉，
     * 保守但永不呈现假数据。 */
    void StartReload()
    {
        if (g_rs.fetchInFlight)
            return;
        GuiPipe::PendingResult p = GuiPipe::SubmitFetchRules();
        if (p.slot >= 0 || p.slot == -2)
        {
            g_rs.fetchPend = p;
            g_rs.fetchInFlight = true;
            if (g_rs.mutateInFlight)
                g_rs.fetchStale = true;
        }
    }

    const char* ActionLabel(RS_U32 action)
    {
        switch (action)
        {
        case RS_ACTION_ALLOW: return "放行";
        case RS_ACTION_BLOCK: return "禁止";
        case RS_ACTION_ASK:   return "询问";
        default:              return "?";
        }
    }

    const char* KindLabel(RS_U32 kind)
    {
        return kind == RS_KIND_NET ? "网络" : "文件";
    }

    const char* FlagsLabel(RS_U32 flags)
    {
        if (flags == RS_RULE_PREFIX)   return "prefix";
        if (flags == RS_RULE_WILDCARD) return "wildcard";
        return "";
    }

    /* 动作徽标着色：放行 Success、禁止 Danger、询问 Warning——低饱和
     * 语义色（RsTheme 语义位），表格扫一眼即分流。 */
    const ImVec4& ActionColor(RS_U32 action)
    {
        switch (action)
        {
        case RS_ACTION_ALLOW: return RsTheme::Color::Success;
        case RS_ACTION_BLOCK: return RsTheme::Color::Danger;
        default:              return RsTheme::Color::Warning;
        }
    }

    /* 带悬停过渡的操作按钮（小尺寸工具按钮）：返回 true=本帧点击。
     * 不走 ImGui::Button 默认肤——ButtonActive 默认亮蓝在基线禁用面，
     * 全链走 RsTheme 语义色 + RsDraw 插值。 */
    bool ToolButton(const char* id, const char* caption, float* anim,
                    float width, float dt, bool enabled)
    {
        ImVec2 size(width, 0.0f); /* 高度 0 = 文本行高 + FramePadding（ImGui 惯例） */
        ImVec2 pos = ImGui::GetCursorScreenPos();
        ImVec2 ts  = ImGui::CalcTextSize(caption);
        float h = ts.y + RsTheme::Metrics::FramePaddingY * 2.0f;
        size.y = h;

        if (!enabled)
            ImGui::BeginDisabled(true);
        ImGui::SetCursorScreenPos(pos);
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

    /* 提交新增：表单校验 → 异步入队（结果完成帧落状态并触发重拉）。
     * 校验纪律与契约对齐：进程/目标非空、不含 TAB/换行（契约无转义层）；
     * prefix 与 wildcard 互斥（flags 单值域，契约成文）；wildcard 时
     * 目标按 "*" 强制——与 RsRules 匹配语义（wildcard 且目标为 "*"
     * 通配一切）对齐。 */
    void SubmitAdd()
    {
        g_rs.formError[0] = '\0';

        if (g_rs.addProcess[0] == '\0' || g_rs.addTarget[0] == '\0')
        {
            std::snprintf(g_rs.formError, sizeof(g_rs.formError), "%s",
                          "进程与目标都不能为空");
            return;
        }
        if (std::strchr(g_rs.addProcess, '\t') != NULL ||
            std::strchr(g_rs.addTarget, '\t') != NULL)
        {
            std::snprintf(g_rs.formError, sizeof(g_rs.formError), "%s",
                          "进程/目标不能含 TAB（协议无转义层）");
            return;
        }
        if (g_rs.addPrefix && g_rs.addWildcard)
        {
            std::snprintf(g_rs.formError, sizeof(g_rs.formError), "%s",
                          "prefix 与 wildcard 只能勾一个");
            return;
        }

        RS_U32 action = RS_ACTION_ALLOW;
        if (g_rs.addAction == 1)      action = RS_ACTION_BLOCK;
        else if (g_rs.addAction == 2) action = RS_ACTION_ASK;
        RS_U32 kind  = g_rs.addKindFile ? RS_KIND_FILE : RS_KIND_NET;
        RS_U32 flags = g_rs.addPrefix   ? RS_RULE_PREFIX
                     : g_rs.addWildcard ? RS_RULE_WILDCARD : 0;

        /* wildcard 语义锚：目标必须是 "*"（RsRules 头注成文）——表单
         * 用户勾 wildcard 时目标强制写 "*"，免语义错配 */
        const char* target = g_rs.addTarget;
        if (g_rs.addWildcard)
            target = "*";

        /* 异步入队（issue #36）：入队即返，成功/失败在完成帧落状态
         * （见 RenderPage 的 Poll 段）。入队失败（队瞬满/参数拒）视同
         * 本地校验错，行内提示。 */
        GuiPipe::PendingResult p = GuiPipe::SubmitAddRule(action, kind,
                                                          g_rs.addProcess, target, flags);
        if (p.slot < 0 && p.slot != -2)
        {
            std::snprintf(g_rs.formError, sizeof(g_rs.formError),
                          "新增未发出（管道队列忙或参数非法），请再点一次");
            return;
        }
        g_rs.mutatePend = p;
        g_rs.mutateInFlight = true;
        g_rs.mutateWasAdd = true;
        if (g_rs.fetchInFlight)
            g_rs.fetchStale = true; /* 在飞拉取先于增删入队——结果是增删前的世界 */
    }

    void SubmitDelete()
    {
        if (g_rs.selected < 0 || g_rs.selected >= (int)g_rs.snapshot.rows.size())
            return;
        RS_U64 serial = g_rs.snapshot.rows[(size_t)g_rs.selected].serial;
        GuiPipe::PendingResult p = GuiPipe::SubmitDeleteRule(serial);
        if (p.slot < 0 && p.slot != -2)
        {
            std::snprintf(g_rs.lastError, sizeof(g_rs.lastError),
                          "删除未发出（管道队列忙），请再点一次");
            return;
        }
        g_rs.mutatePend = p;
        g_rs.mutateInFlight = true;
        g_rs.mutateWasAdd = false;
        if (g_rs.fetchInFlight)
            g_rs.fetchStale = true; /* 同上：在飞拉取结果按陈旧处理 */
    }

    /* 新增子窗口：模态形（同一帧内盖在主表上层；v1 不做真 modal，
     * 子窗口在场时主表操作自然被遮挡——交互语义已够）。 */
    void RenderAddForm(float dt)
    {
        ImGui::SetNextWindowSize(ImVec2(460, 0), ImGuiCond_Appearing);
        bool open = g_rs.showAdd;
        if (!ImGui::Begin("新增规则##guiadd", &open,
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize))
        {
            ImGui::End();
            return;
        }
        if (!open)
            g_rs.showAdd = false;

        /* 类别单选：file/net（issue 原文：类别 file/net 单选） */
        ImGui::TextUnformatted("类别");
        ImGui::SameLine();
        if (ImGui::RadioButton("文件##kind", g_rs.addKindFile == 1))
            g_rs.addKindFile = 1;
        ImGui::SameLine();
        if (ImGui::RadioButton("网络##kind", g_rs.addKindFile == 0))
            g_rs.addKindFile = 0;

        /* 动作单选：allow/block/ask */
        ImGui::TextUnformatted("动作");
        ImGui::SameLine();
        if (ImGui::RadioButton("放行##act", g_rs.addAction == 0)) g_rs.addAction = 0;
        ImGui::SameLine();
        if (ImGui::RadioButton("禁止##act", g_rs.addAction == 1)) g_rs.addAction = 1;
        ImGui::SameLine();
        if (ImGui::RadioButton("询问##act", g_rs.addAction == 2)) g_rs.addAction = 2;

        /* 进程/目标输入 */
        ImGui::TextUnformatted("进程");
        ImGui::SameLine(64.0f);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##proc", "映像全路径，如 C:\\Apps\\tool.exe（整串匹配，忽略大小写）",
                                 g_rs.addProcess, sizeof(g_rs.addProcess));
        ImGui::TextUnformatted("目标");
        ImGui::SameLine(64.0f);
        ImGui::SetNextItemWidth(-1.0f);
        ImGui::InputTextWithHint("##tgt", g_rs.addKindFile ? "文件/目录路径（prefix 时以 \\ 结尾）" : "ip:port、纯 ip 或域名（可带 :端口；域名由服务解析展开成等价 ip 规则）",
                                 g_rs.addTarget, sizeof(g_rs.addTarget));

        /* 标志复选（互斥在提交时校验，不在这里做联动 disable——错误
         * 提示比禁用更能让用户理解约束） */
        ImGui::Checkbox("prefix 前缀匹配（目录树）##flg", &g_rs.addPrefix);
        ImGui::SameLine();
        ImGui::Checkbox("wildcard 通配全部目标##flg", &g_rs.addWildcard);
        if (g_rs.addWildcard)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
            ImGui::TextUnformatted("wildcard 生效时目标按 \"*\" 上桌（通配该类别一切）");
            ImGui::PopStyleColor();
        }

        /* 表单内错误（红字行内展示——不弹框） */
        if (g_rs.formError[0] != '\0')
        {
            ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
            ImGui::TextUnformatted(g_rs.formError);
            ImGui::PopStyleColor();
        }

        /* 提交/取消——在飞期间提交禁用（连点只发一条；管道队列串行，
         * 结果回帧后自然解禁） */
        static float submitAnim = 0.0f;
        static float cancelAnim = 0.0f;
        if (ToolButton("##submitadd", ICON_FA_CHECK "  确定新增", &submitAnim, 140.0f, dt,
                       !g_rs.mutateInFlight))
            SubmitAdd();
        ImGui::SameLine();
        if (ToolButton("##canceladd", "取消", &cancelAnim, 90.0f, dt, true))
            g_rs.showAdd = false;

        ImGui::End();
    }
}

void GuiRules::Invalidate()
{
    g_rs.loaded = false;
}

void GuiRules::RenderPage(bool* pipesDirty)
{
    ImGuiIO& io = ImGui::GetIO();
    float dt = io.DeltaTime;
    if (pipesDirty != NULL)
        *pipesDirty = false;

    /* 增删完成帧置位的脏标记兑现（跨帧语义：完成帧与点击帧不一是
     * 同一帧——异步入队后结果晚一个往返才到，pipesDirty 的呈现点
     * 在结果帧而不在点击帧） */
    if (g_rs.pipesDirtyOut)
    {
        if (pipesDirty != NULL)
            *pipesDirty = true;
        g_rs.pipesDirtyOut = false;
    }

    /* ---- 在飞请求的完成消费（issue #36：UI 帧内只消费已到数据）---- */
    if (g_rs.fetchInFlight && GuiPipe::PollReady(g_rs.fetchPend))
    {
        GuiPipe::RulesResult r = GuiPipe::TakeRules(g_rs.fetchPend);
        g_rs.fetchInFlight = false;
        if (g_rs.fetchStale)
        {
            /* 陈旧拉取（增删前发出的）：结果丢弃，立即补拉——服务端
             * 是唯一事实源，增删后的真相必须重新上桌 */
            g_rs.fetchStale = false;
            g_rs.loaded = false;
        }
        else
        {
            ApplyFetchResult(std::move(r));
        }
    }
    if (g_rs.mutateInFlight && GuiPipe::PollReady(g_rs.mutatePend))
    {
        GuiPipe::SimpleResult r = GuiPipe::TakeSimple(g_rs.mutatePend);
        g_rs.mutateInFlight = false;
        if (r.ok)
        {
            g_rs.infoFade = 1.0f;
            std::snprintf(g_rs.lastInfo, sizeof(g_rs.lastInfo), "%s",
                          g_rs.mutateWasAdd ? "规则已新增" : "规则已删除");
            g_rs.lastError[0] = '\0';
            g_rs.formError[0] = '\0';
            g_rs.showAdd = false;
            g_rs.pipesDirtyOut = true; /* 增删生效：通知 GuiMain 提前心跳 */
            StartReload();             /* 服务端是唯一事实源，快照立即重拉 */
        }
        else
        {
            std::snprintf(g_rs.mutateWasAdd ? g_rs.formError : g_rs.lastError,
                          g_rs.mutateWasAdd ? sizeof(g_rs.formError) : sizeof(g_rs.lastError),
                          "%s失败：%s", g_rs.mutateWasAdd ? "新增" : "删除",
                          r.error.c_str());
            if (!g_rs.mutateWasAdd)
                g_rs.lastInfo[0] = '\0';
        }
    }

    if (!g_rs.loaded && !g_rs.fetchInFlight)
        StartReload();

    /* ---- 工具行：过滤框 + 新增 + 删除 + 刷新（+右对齐计数）----
     * 行首记下行宽（光标流内 GetContentRegionAvail 的剩余是到行右缘
     * 的距离），末端手工定位右对齐——ImGui 无原生右对齐。 */
    float rowRight = 0.0f;
    {
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(ICON_FA_MAGNIFYING_GLASS);
        ImGui::PopStyleColor();
        ImGui::SameLine();
        ImGui::SetNextItemWidth(260.0f);
        ImGui::InputTextWithHint("##rulefilter", "按进程过滤……",
                                 g_rs.filter, sizeof(g_rs.filter));
        ImGui::SameLine();
        rowRight = ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x;

        if (ToolButton("##addrule", ICON_FA_PLUS "  新增规则", &g_rs.addBtnAnim, 130.0f, dt, true))
        {
            g_rs.showAdd = true;
            g_rs.formError[0] = '\0';
        }
        ImGui::SameLine();

        bool canDel = !g_rs.mutateInFlight &&
                      g_rs.selected >= 0 &&
                      g_rs.selected < (int)g_rs.snapshot.rows.size();
        if (ToolButton("##delrule", ICON_FA_TRASH "  删除选中", &g_rs.delBtnAnim, 130.0f, dt, canDel))
            SubmitDelete();
        /* 选中行提示（issue #36 第三项）：过滤视图下选中行可能已被滤出
         * 视野，删除按钮可用但删的是看不见的行——tooltip 亮出选中行
         * 的进程/目标，删什么一眼可核；行被过滤出视野时（删的是看不见
         * 的行）追加一行明示。只在可用态挂：禁用态本就删不动，无需说明
         * （且禁用态 = 未选中或在飞，没有可说的行）。 */
        if (canDel && ImGui::IsItemHovered())
        {
            const GuiPipe::RuleRow& sel = g_rs.snapshot.rows[(size_t)g_rs.selected];
            bool filteredOut = !ContainsCaseInsensitive(sel.process.c_str(), g_rs.filter);
            ImGui::SetTooltip("将删除选中行：\n进程：%s\n目标：%s%s",
                              sel.process.c_str(), sel.target.c_str(),
                              filteredOut ? "\n（该行当前被过滤出视野——删的是看不见的行）" : "");
        }
        ImGui::SameLine();

        if (ToolButton("##refreshrules", ICON_FA_ROTATE "  刷新", &g_rs.refreshBtnAnim, 100.0f, dt,
                       !g_rs.fetchInFlight))
            StartReload();

        /* 行数统计右对齐 */
        char cnt[64];
        std::snprintf(cnt, sizeof(cnt), "%u 条规则", (unsigned)g_rs.snapshot.rows.size());
        ImGui::SameLine();
        float targetX = rowRight - ImGui::CalcTextSize(cnt).x - ImGui::GetStyle().WindowPadding.x;
        if (targetX > ImGui::GetCursorPosX())
            ImGui::SetCursorPosX(targetX);
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
        ImGui::TextUnformatted(cnt);
        ImGui::PopStyleColor();
    }

    /* ---- 操作结果行内提示（错误红/成功绿淡出）---- */
    if (g_rs.lastError[0] != '\0')
    {
        ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::Danger);
        ImGui::TextUnformatted(g_rs.lastError);
        ImGui::PopStyleColor();
    }
    else if (g_rs.lastInfo[0] != '\0' && g_rs.infoFade > 0.02f)
    {
        g_rs.infoFade = RsDraw::Toward(g_rs.infoFade, 0.0f, 1.2f, dt);
        ImVec4 ok = RsTheme::Color::Success;
        ok.w *= g_rs.infoFade;
        ImGui::PushStyleColor(ImGuiCol_Text, ok);
        ImGui::TextUnformatted(g_rs.lastInfo);
        ImGui::PopStyleColor();
    }

    ImGui::Spacing();

    /* ---- 规则表：序号/动作/类别/进程/目标/标志（issue 原文列序）---- */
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
        if (ImGui::BeginTable("##rulestable", 6, tflags,
                              ImVec2(avail.x - 8.0f, tableH - 12.0f)))
        {
            ImGui::TableSetupScrollFreeze(0, 1);
            ImGui::TableSetupColumn("序号", ImGuiTableColumnFlags_WidthFixed, 60.0f);
            ImGui::TableSetupColumn("动作", ImGuiTableColumnFlags_WidthFixed, 64.0f);
            ImGui::TableSetupColumn("类别", ImGuiTableColumnFlags_WidthFixed, 56.0f);
            ImGui::TableSetupColumn("进程", ImGuiTableColumnFlags_WidthStretch, 2.2f);
            ImGui::TableSetupColumn("目标", ImGuiTableColumnFlags_WidthStretch, 2.2f);
            ImGui::TableSetupColumn("标志", ImGuiTableColumnFlags_WidthFixed, 76.0f);
            ImGui::TableHeadersRow();

            for (size_t i = 0; i < g_rs.snapshot.rows.size(); ++i)
            {
                const GuiPipe::RuleRow& row = g_rs.snapshot.rows[i];
                if (!ContainsCaseInsensitive(row.process.c_str(), g_rs.filter))
                    continue;

                ImGui::TableNextRow();
                ImGui::TableNextColumn();

                /* 选中行：首列 selectable 跨全列（SpanAllColumns——点击
                 * 行内任意列位置都归本 selectable 命中；AllowOverlap 让
                 * 后续列的文本 hover tooltip 仍可达）。 */
                char serialStr[32];
                std::snprintf(serialStr, sizeof(serialStr), "%llu",
                              (unsigned long long)row.serial);
                bool isSel = ((int)i == g_rs.selected);
                if (ImGui::Selectable(serialStr, isSel,
                                      ImGuiSelectableFlags_SpanAllColumns |
                                      ImGuiSelectableFlags_AllowOverlap))
                {
                    g_rs.selected = (int)i;
                }

                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, ActionColor(row.action));
                ImGui::TextUnformatted(ActionLabel(row.action));
                ImGui::PopStyleColor();

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(KindLabel(row.kind));

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.process.c_str());
                if (ImGui::IsItemHovered() && row.process.size() > 40)
                    ImGui::SetTooltip("%s", row.process.c_str());

                ImGui::TableNextColumn();
                ImGui::TextUnformatted(row.target.c_str());
                if (ImGui::IsItemHovered() && row.target.size() > 40)
                    ImGui::SetTooltip("%s", row.target.c_str());

                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                ImGui::TextUnformatted(FlagsLabel(row.flags));
                ImGui::PopStyleColor();
            }

            if (g_rs.snapshot.rows.empty())
            {
                ImGui::TableNextRow();
                ImGui::TableNextColumn();
                ImGui::PushStyleColor(ImGuiCol_Text, RsTheme::Color::TextDim);
                if (g_rs.fetchInFlight)
                    ImGui::TextUnformatted("（规则拉取中……）");
                else if (g_rs.snapshot.ok)
                    ImGui::TextUnformatted("（无规则——点「新增规则」或等弹框决策落规则）");
                else
                    ImGui::TextUnformatted("（规则拉取失败——服务未起跑？）");
                ImGui::PopStyleColor();
            }
            ImGui::EndTable();
        }
    }

    if (g_rs.showAdd)
        RenderAddForm(dt);
}
