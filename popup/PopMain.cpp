/*
 * PopMain.cpp — RingSealPop.exe 入口与生命周期编排（issue #9）。
 *
 * 弹框进程三种活法：
 *   1. 默认模式：服务拉起时管道可达 → 单窗壳起跑，有待决弹窗，无待决
 *      且剪贴板接管关 → 退出（「常驻条件不满足才退出」，issue 原文）；
 *   2. 常驻模式：CLIP_MODE 报接管开 → 窗隐藏（保留消息泵与渲染循环），
 *      PopHook 钩子宿主在岗，事件转发服务——会话 0 的服务收不到用户
 *      会话的输入与剪贴板消息，这就是常驻模式的职责；
 *   3. 死亡值守：任何状态下服务断开（管道 EOF/写失败）→ 还有待决窗则
 *      完成默认决策后退出（回执无处可去，但「完成默认决策」是用户可
 *      感知的收口——窗口不僵死）；无待决即时退。
 *
 * 单实例：命名互斥体——服务保证一次拉起一个（SvcPopup 管实例上限 1），
 * 互斥体兜手工双开/异常重拉的病态面；撞实例直接退，不与在跑实例抢管。
 *
 * 线程模型：UI/主线程（本线程，RsApp 渲染循环）+ PopPipe 读取线程 +
 * 常驻时 PopHook 钩子线程。退出路径：render_frame 返 false → RsApp
 * 逆序清理 → main 收 PopHook/PopPipe → 进程退。
 */

#include <windows.h>

#include "PopPipe.h"
#include "../ui-base/RsApp.h"

namespace
{
    /* 窗口逻辑尺寸（与 PopUi 排版常量同源——壳客户区即 ImGui 画布） */
    constexpr int kWndW = 520;
    constexpr int kWndH = 480;

    struct PopState
    {
        bool          hasAsk;   /* 当前有待决窗在岗 */
        RS_U64        serial;   /* 当前待决序号（回执对照键） */
        RS_KERNEL_ASK ask;      /* 当前待决副本（死亡值守默认回执用） */
        bool          hookOn;   /* 钩子宿主是否在岗 */
        bool          visible;  /* 壳窗口当前可见（隐藏/展现的幂等边） */
        unsigned long long startTick; /* 进程起跑 GetTickCount64（启动宽限用） */
    };

    PopState g_st;

    /* 启动宽限（毫秒）：弹框因服务有 ask 要发而被拉起，但首帧（ASK 或
     * CLIP_MODE）从服务写出到本进程读取线程入队要跨「进程拉起 + DX11
     * 壳初始化」整段——宽限内「无待决且接管关」不算真满足。取值的锚：
     * 服务侧 REGISTER 等待窗口 RS_POP_CONNECT_WAIT_MS 是 10s（SvcPopup.c），
     * 首帧在其后毫秒级写出；宽限取同量级的一半即绰绰有余，又不至于让
     * 「误判退出」的窗口长到服务把 ask 写给一具僵尸。 */
    constexpr unsigned long long kStartupGraceMs = 5000;

    /* 决策落定：回执 + 清待决态。serial 必须与当前待决一致（守卫错序）。 */
    void Settle(RS_U32 decision)
    {
        if (!g_st.hasAsk)
            return;
        PopPipe::SendDecision(g_st.serial, decision);
        g_st.hasAsk = false;
    }

    /* 常驻判定（issue 原文：常驻条件 = 有待决 或 剪贴板接管开；
     * 「接管开→常驻；关→退出常驻」，开关事实源是服务的 CLIP_MODE 帧）。
     *
     * 启动竞态（issue #6 成文细则）：弹框被拉起时接管可能已开，CLIP_MODE
     * 帧在路上；宽限期内「FramesSeen()==0 且进程年轻」视为常驻待证——
     * 过早退出会把 CLIP_MODE 留给僵尸，接管面整面瘫痪（无新 ask 就
     * 再没拉起机会）。宽限内进程活着等帧零成本。 */
    bool ShouldReside()
    {
        if (g_st.hasAsk || PopPipe::ClipMode() != 0)
            return true;
        if (PopPipe::FramesSeen() == 0 &&
            GetTickCount64() - g_st.startTick < kStartupGraceMs)
            return true;
        return false;
    }

    /* 渲染帧回调：每帧编排——断线值守、出队新待决、窗口显隐、钩子开关、
     * 渲染当前待决、退出判定。返回 false 请求退出主循环。 */
    bool FrameFn(void*)
    {
        /* ---- 服务断开值守（issue 原文：还有待决窗则完成默认决策后退出） */
        if (PopPipe::IsDisconnected())
        {
            if (g_st.hasAsk)
            {
                /* 默认决策与倒计时到 0 同源同值：RS_DEC_ALLOW_ONCE
                 * （与内核超时行为一致——PopUi.cpp 头注成文段）。回执
                 * 写在断管上必然失败，但「完成默认决策」的动作语义是
                 * 收口本身：窗口不僵死、状态清零、走退出。 */
                Settle(RS_DEC_ALLOW_ONCE);
            }
            return false; /* 断开即退——重拉是服务的事（SvcPopup 语义） */
        }

        /* ---- 钩子宿主开关先行：CLIP_MODE 到帧即装钩，不等首个待决
         * （常驻型的常态就是全程无待决——钩子是它存在的理由）---- */
        bool wantHook = (PopPipe::ClipMode() != 0);
        if (wantHook && !g_st.hookOn)
        {
            if (PopHook::Start())
                g_st.hookOn = true;
            /* 起不来不致命：常驻身份保留（管道仍在），事件面暂缺——
             * 下帧重试，不在这里判死刑。 */
        }
        else if (!wantHook && g_st.hookOn)
        {
            PopHook::Stop();
            g_st.hookOn = false;
        }

        /* ---- 出队下一条（一次一窗：当前条回执后才吃下一条）---- */
        if (!g_st.hasAsk)
        {
            RS_KERNEL_ASK next;
            if (PopPipe::TryPopPending(&next))
            {
                g_st.ask    = next;
                g_st.serial = next.serial;
                g_st.hasAsk = true;
                PopUi::BeginAsk(next);
            }
        }

        /* ---- 窗口显隐：有待决必现身 + 置顶；无待决的常驻形隐藏 ---- */
        HWND hwnd = RsApp::Hwnd();
        if (g_st.hasAsk && !g_st.visible)
        {
            ShowWindow(hwnd, SW_SHOW);
            /* HWND_TOPMOST 置顶（issue 原文：弹框期间置顶——Win32 层
             * SetWindowPos，壳窗口参数） */
            SetWindowPos(hwnd, HWND_TOPMOST, 0, 0, 0, 0,
                         SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
            SetForegroundWindow(hwnd);
            g_st.visible = true;
        }
        else if (!g_st.hasAsk && g_st.visible)
        {
            ShowWindow(hwnd, SW_HIDE);
            g_st.visible = false;
        }

        /* ---- 渲染当前待决；点选/超时落定 ---- */
        if (g_st.hasAsk)
        {
            RS_U32 picked = PopUi::RenderFrame();
            if (picked != 0)
                Settle(picked);
        }

        /* ---- 退出判定（issue 原文：常驻条件不满足才退出）---- */
        if (!ShouldReside())
            return false;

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

    /* 单实例（命名互斥体）：Local\ 会话域——弹框是用户会话组件，
     * 全局域会跨会话误锁（多会话并存时各会话一份弹框是正确形态）。 */
    HANDLE mutex = CreateMutexW(NULL, TRUE, L"Local\\RingSealPopInstance");
    if (mutex == NULL)
        return 2;
    if (GetLastError() == ERROR_ALREADY_EXISTS)
    {
        CloseHandle(mutex);
        return 0; /* 已有实例在跑：静默退——它接着伺候管道 */
    }

    /* 连管 + REGISTER：服务不可达即退（弹框由服务按需拉起，先跑弹框
     * 是病态序——没人等它，活着也是孤儿）。 */
    if (!PopPipe::Start())
    {
        CloseHandle(mutex);
        return 3;
    }

    RsApp::Desc desc = {};
    desc.title        = L"RingSeal 权限请求";
    desc.width        = kWndW;
    desc.height       = kWndH;
    desc.resizable    = false;
    desc.startHidden  = true; /* 无待决不闪现；首条 ASK 到达时现身 */
    desc.render_frame = &FrameFn;

    int rc = RsApp::Run(desc);

    /* 逆序收尾：钩子先散（它还在经管道写事件），管道后收 */
    PopHook::Stop();
    PopPipe::Stop();
    CloseHandle(mutex);
    return rc;
}
