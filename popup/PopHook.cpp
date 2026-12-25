/*
 * PopHook.cpp — 常驻钩子宿主：WH_KEYBOARD_LL + 剪贴板变更监听，事件经
 * 管道报服务。
 *
 * 为什么钩子住在弹框进程（issue #9 原话成文）：会话 0 的服务收不到用户
 * 会话的输入与剪贴板消息——低级键盘钩子的回调在「安装钩子的线程」上下文
 * 执行，AddClipboardFormatListener 的变更通知投递到调用线程的窗口，两者
 * 都必须由用户会话内的进程承担；弹框是唯一常驻用户会话的组件。
 *
 * 本单的边界（issue 原文）：只落「钩子安装/泵/转发」骨架——Ctrl+V 组合
 * 的语义判定、剪贴板管控策略归剪贴板单接手；转发消息面 RS_POP_CLIP_EVENT
 * 的契约形在 common/RsProto.h（只加不改）。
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

    /* 剪贴板写入者反查（issue 原文链路）：GetClipboardOwner → 窗口线程
     * 进程 → 进程映像全路径。归属不可考（owner NULL/跨会话对象/权限
     * 不足）按 pid=0 + 空串上报——事件本身不丢，身份存疑由服务侧取舍。 */
    void ReportClipboardChange()
    {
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
                HANDLE hProc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,
                                           FALSE, ownerPid);
                if (hProc != NULL)
                {
                    WCHAR path[RS_PROCESS_MAX];
                    DWORD cap = RS_PROCESS_MAX;
                    if (QueryFullProcessImageNameW(hProc, 0, path, &cap))
                        CopyImage(image, path);
                    CloseHandle(hProc);
                }
            }
        }

        PopPipe::SendClipEvent(pid, RS_CLIP_EVENT_CHANGE, 0, image);
    }

    LRESULT CALLBACK LowLevelKeyboardProc(int code, WPARAM wparam, LPARAM lparam)
    {
        if (code == HC_ACTION &&
            (wparam == WM_KEYDOWN || wparam == WM_SYSKEYDOWN))
        {
            const KBDLLHOOKSTRUCT* kb =
                reinterpret_cast<const KBDLLHOOKSTRUCT*>(lparam);
            /* 每次按下都报（不过滤 VK——Ctrl+V 的组合判定归剪贴板单，
             * 钩子宿主只做忠实转发；注入事件不区分，服务侧自行取舍）。
             * 注意：回调在系统超时预算内必须返回，SendClipEvent 的写管
             * 是本地小帧同步写，微秒级——预算内安全。 */
            PopPipe::SendClipEvent(0, RS_CLIP_EVENT_KEY, kb->vkCode, NULL);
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
