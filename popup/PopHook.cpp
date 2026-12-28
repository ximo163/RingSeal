/*
 * PopHook.cpp — 常驻钩子宿主：WH_KEYBOARD_LL + 剪贴板变更监听，事件经
 * 管道报服务。
 *
 * 为什么钩子住在弹框进程（issue #9 原话成文）：会话 0 的服务收不到用户
 * 会话的输入与剪贴板消息——低级键盘钩子的回调在「安装钩子的线程」上下文
 * 执行，AddClipboardFormatListener 的变更通知投递到调用线程的窗口，两者
 * 都必须由用户会话内的进程承担；弹框是唯一常驻用户会话的组件。
 *
 * issue #6 语义落定（本文件的职责扩面）：
 *
 *   Ctrl+V 判定 —— VK_V 且 Ctrl 按下 且 非注入合成键（KBDLLHOOKSTRUCT
 *   的 LLMHF_INJECTED 标志置位 = 来源是 SendInput/keybd_event 合成，
 *   软件可伪造按键骗放行，一律忽略；真实键盘输入无此标志）。判定成立
 *   才上报——服务侧不需要看全部按键流，剪贴板单只消费 Ctrl+V 一种。
 *   目标前台进程（粘贴落点）在此随帧：GetForegroundWindow → 线程进程 →
 *   映像全路径。会话 0 的服务反查不到用户会话的前台（时刻也转瞬即逝），
 *   「含目标前台进程 PID/映像」只能由本进程取。
 *
 *   剪贴板变更 —— WM_CLIPBOARDUPDATE 到达即查写入者（GetClipboardOwner
 *   链路）+ 读文本数据本体（CF_UNICODETEXT，≤ RS_CLIP_TEXT_MAX 随帧，
 *   超限或非文本只报元信息——大对象口径见 RsProto.h 成文）。
 *   **回环抑制**：剪贴板含 RingSealClip 标记格式（服务自己的遮蔽写）
 *   时不上报——否则遮蔽写→上报→服务再遮蔽死循环，且日志被自己的
 *   遮蔽动作刷满。标记格式名与服务侧同一字面量（"RingSealClip"，
 *   契约外共享常量，两侧各自注册同名私有格式——RegisterClipboardFormat
 *   对同名返回同一值）。
 *
 * 线程模型：独立钩子线程一条——低级键盘钩子要求安装线程跑消息泵，弹框
 * 主线程是 ImGui 渲染循环（PeekMessage 不阻塞），钩子泵放主线程会在无
 * 输入时饿死渲染、在渲染繁忙时延迟钩子回调（系统对 LL 钩子有超时预算，
 * 超预算直接丢事件）；独立线程 GetMessage 阻塞泵是最简正确形。
 */

#include "PopPipe.h"

#include <cstring>

namespace
{
    HANDLE gHookThread = NULL;
    DWORD  gHookTid    = 0;

    /* 遮蔽标记格式名：与服务侧 SvcClip 同一字面量（两侧各自
     * RegisterClipboardFormat，同名返回同一格式值——Win32 保证）。 */
    const WCHAR kMarkerFormatName[] = L"RingSealClip";

    /* Win32 对字母/数字键不具名 VK 宏——虚拟键码即 ASCII 大写码位
     * （Microsoft Learn「Virtual-Key Codes」成文）。明示常量防误读。 */
    constexpr DWORD kVkV = 0x56; /* 'V' */

    /* 抄入帧的映像串缓冲：定宽域，超长截断保 NUL（同 PopPipe 的纪律） */
    void CopyImage(RS_WCHAR* dst, const WCHAR* src)
    {
        unsigned n = 0;
        if (src != NULL)
        {
            for (; n + 1 < RS_PROCESS_MAX && src[n] != L'\0'; ++n)
                dst[n] = (RS_WCHAR)src[n];
        }
        dst[n] = 0;
    }

    /* 进程映像反查（owner/Ctrl+V 目标共用链路）：pid → 映像全路径。
     * 权限不足/进程已退按空串收口——身份存疑由服务侧取舍，事件本身不丢。 */
    void ResolveImage(DWORD pid, RS_WCHAR* outImage)
    {
        outImage[0] = 0;
        if (pid == 0)
            return;
        HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                   FALSE, pid);
        if (hProc != NULL)
        {
            WCHAR path[RS_PROCESS_MAX];
            DWORD cap = RS_PROCESS_MAX;
            if (QueryFullProcessImageNameW(hProc, 0, path, &cap))
                CopyImage(outImage, path);
            CloseHandle(hProc);
        }
    }

    /* 剪贴板文本数据本体提取（调用方已持剪贴板打开——同窗多次
     * GetClipboardData 是既定模式；OpenClipboard  serialized 语义下
     * 开两次反而徒增竞争）。剪贴板数据的 NUL 语义即终结（内嵌 NUL
     * 截首段——与契约成文一致）。返回是否有文本可携带。 */
    bool ExtractTextLocked(RS_WCHAR* outText, unsigned capChars)
    {
        outText[0] = 0;
        HANDLE hData = GetClipboardData(CF_UNICODETEXT);
        if (hData == NULL)
            return false;
        const WCHAR* src =
            reinterpret_cast<const WCHAR*>(GlobalLock(hData));
        if (src == NULL)
            return false;
        unsigned n = 0;
        for (; n + 1 < capChars && src[n] != L'\0'; ++n)
            outText[n] = (RS_WCHAR)src[n];
        outText[n] = 0;
        GlobalUnlock(hData);
        return true;
    }

    /* 剪贴板写入者反查（issue 原文链路）：GetClipboardOwner → 窗口线程
     * 进程 → 进程映像全路径。归属不可考（owner NULL/跨会话对象/权限
     * 不足）按 pid=0 + 空串上报——事件本身不丢，身份存疑由服务侧取舍。 */
    void ReportClipboardChange()
    {
        /* 回环抑制 + 文本本体提取共用一次剪贴板打开：先判标记格式在场
         * （服务自己的遮蔽写——不上报，否则遮蔽→上报→再遮蔽死循环，
         * 且日志被自己的遮蔽动作刷满），在场即收工；不在场才读
         * CF_UNICODETEXT 数据本体。判据只看标记格式在不在场不看写入
         * 者身份：遮蔽窗内服务的真实内容发布（Ctrl+V 放行）同样含标记，
         * 一律以「含标记即服务写」为准，简洁且无环。 */
        UINT markerFmt = RegisterClipboardFormatW(kMarkerFormatName);
        if (markerFmt != 0 && IsClipboardFormatAvailable(markerFmt) != 0)
            return;

        RS_WCHAR textBody[RS_CLIP_TEXT_MAX + 1u];
        bool haveText = false;
        if (OpenClipboard(NULL) != 0)
        {
            /* 文本数据本体（小数据走管道）：≤ RS_CLIP_TEXT_MAX 随帧；
             * 超限或非文本格式按元信息口径（位图等大对象 v1 不存本体，
             * 服务侧 SvcClip 头注成文，契约 clipFlags 位 0 判别）。 */
            if (IsClipboardFormatAvailable(CF_UNICODETEXT) != 0)
                haveText = ExtractTextLocked(textBody, RS_CLIP_TEXT_MAX + 1u);
            CloseClipboard();
        }

        RS_WCHAR image[RS_PROCESS_MAX];
        image[0] = 0;
        DWORD pid = 0;

        HWND owner = GetClipboardOwner();
        if (owner != NULL)
        {
            DWORD ownerPid = 0;
            GetWindowThreadProcessId(owner, &ownerPid);
            if (ownerPid != 0)
            {
                pid = ownerPid;
                ResolveImage(ownerPid, image);
            }
        }

        PopPipe::SendChangeEvent(pid, image, haveText ? textBody : NULL);
    }

    /* Ctrl+V 目标前台进程：粘贴落点是按键瞬间的前台窗口所属进程。
     * 前台不可考（无前台窗/权限不足）按 pid=0 + 空串上报——服务侧
     * 放行窗不因目标不明而拒开（用户按键是事实），日志如实记 0。 */
    void ResolveForegroundTarget(DWORD* outPid, RS_WCHAR* outImage)
    {
        *outPid = 0;
        outImage[0] = 0;

        HWND fore = GetForegroundWindow();
        if (fore == NULL)
            return;
        DWORD pid = 0;
        GetWindowThreadProcessId(fore, &pid);
        if (pid == 0)
            return;
        *outPid = pid;
        ResolveImage(pid, outImage);
    }

    LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam)
    {
        if (code == HC_ACTION &&
            (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN))
        {
            const KBDLLHOOKSTRUCT* kb =
                reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
            /* issue #6 判定（弹框侧收口，服务只看判定成立的帧）：
             *   VK_V 且 Ctrl 按下 且 非 LLMHF_INJECTED 合成键。
             * LLMHF_INJECTED 置位 = 来源是 SendInput/keybd_event——软件
             * 可伪造按键骗放行，一律忽略；真实键盘输入无此标志。
             * Ctrl 状态用 GetAsyncKeyState 现查（钩子回调与用户按键同
             * 一输入流，LL 钩子回调在事件派生前跑——此刻的 Ctrl 状态
             * 就是本次组合的真实状态；VK_CONTROL 任一左右皆算）。 */
            if (kb->vkCode == kVkV &&
                (kb->flags & LLMHF_INJECTED) == 0 &&
                (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0)
            {
                DWORD    targetPid = 0;
                RS_WCHAR targetImage[RS_PROCESS_MAX];

                ResolveForegroundTarget(&targetPid, targetImage);
                /* 写管是本地小帧同步写，微秒级——LL 钩子超时预算内
                 * 安全（同 issue #9 成文）。 */
                PopPipe::SendCtrlVEvent(kb->vkCode, targetPid, targetImage);
            }
        }
        return CallNextHookEx(NULL, code, wparam, lparam);
    }

    /* 辅助窗过程：只伺候剪贴板变更通知一件差事 */
    LRESULT CALLBACK HookWndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam)
    {
        if (msg == WM_CLIPBOARDUPDATE)
        {
            ReportClipboardChange();
            return 0;
        }
        return DefWindowProcW(hwnd, msg, wparam, lparam);
    }

    DWORD WINAPI HookThreadProc(LPVOID)
    {
        /* 隐藏辅助窗：剪贴板通知必须投到本线程的窗口（消息-only 窗
         * HWND_MESSAGE 不显示不参与 Z 序）。 */
        WNDCLASSW wc;
        std::memset(&wc, 0, sizeof(wc));
        wc.lpfnWndProc   = &HookWndProc;
        wc.hInstance     = GetModuleHandleW(NULL);
        wc.lpszClassName = L"RingSealPopHookSink";
        if (RegisterClassW(&wc) == 0 && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
            return 1;

        HWND sink = CreateWindowExW(0, wc.lpszClassName, L"RingSealPopHookSink",
                                    0, 0, 0, 0, 0, HWND_MESSAGE, NULL,
                                    wc.hInstance, NULL);
        if (sink == NULL)
            return 1;

        HHOOK hook = SetWindowsHookExW(WH_KEYBOARD_LL, &LowLevelKeyboardProc,
                                       GetModuleHandleW(NULL), 0);
        bool clipListening = false;
        if (hook != NULL)
            clipListening = AddClipboardFormatListener(sink) != FALSE;
        /* 钩子装不上时本线程形同虚设——仍留泵（退出路径一致），事件面
         * 空缺由服务侧按「常驻但无事件」检测；v1 不细化上报装钩失败。 */

        MSG msg;
        while (GetMessageW(&msg, NULL, 0, 0) > 0)
        {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        /* 逆序清理（每条资源都有对应释放） */
        if (clipListening)
            RemoveClipboardFormatListener(sink);
        if (hook != NULL)
            UnhookWindowsHookEx(hook);
        DestroyWindow(sink);
        UnregisterClassW(wc.lpszClassName, wc.hInstance);
        return 0;
    }
}

bool PopHook::Start()
{
    if (gHookThread != NULL)
        return true; /* 幂等：已起 */
    gHookThread = CreateThread(NULL, 0, &HookThreadProc, NULL, 0, &gHookTid);
    return gHookThread != NULL;
}

void PopHook::Stop()
{
    if (gHookThread == NULL)
        return;
    /* 投递线程内退出：GetMessage 泵收到 WM_QUIT 收尾（线程内逆序清理
     * 在泵退出后自然走完）。本线程只有自有泵一处循环，PostThreadMessage
     * 的模态循环丢失风险面不存在。 */
    PostThreadMessageW(gHookTid, WM_QUIT, 0, 0);
    WaitForSingleObject(gHookThread, 3000);
    CloseHandle(gHookThread);
    gHookThread = NULL;
    gHookTid = 0;
}
