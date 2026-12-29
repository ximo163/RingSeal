/*
 * GuiPipe.cpp — \\.\pipe\RingSealUi 行协议客户端（主界面侧，issue #10）；
 * 后台管道线程化（issue #36 主项）。
 *
 * 契约成文于 common/RsProto.h 尾部「UI 管道行协议」一节——本文件照它
 * 实现客户端，两端一份契约：UTF-8 文本行 \n 结尾，一行一条请求，响应
 * 多行文本以单独一行 END 收尾，参数 TAB 分隔。
 *
 * 线程模型（issue #36 成文，替掉 #10 登记的「UI 线程独占」单线程取舍）：
 *
 *   **谁发**——UI 线程：SubmitXxx 逐词接口把请求行填进该词型的专槽、
 *   置 Pending 后即返回（UI 帧内从此零管道 I/O——服务离线/半活时
 *   Connect 的退避窗口（8×250ms ≈ 2s）发生在工作线程，不再冻结渲染
 *   帧）；后续帧用 PollReady 探完成、TakeXxx 取走结果（拷贝出槽 +
 *   还槽）。
 *
 *   **谁收**——专属后台管道线程一条（_beginthreadex，gui 进程生命
 *   周期内常驻）：扫槽发现 Pending 即串行执行「Connect（按需，含退避
 *   窗）→ WriteAll → ReadSome 至 END 行 → 词法解析进结果槽」全程，
 *   完成置 Ready。同一时刻只执行一个请求——与服务端「一次一个连接」
 *   模型天然咬合。
 *
 *   **交接点**——一词型一专槽（不用共享环形队列：环槽跨回绕撞槽时
 *   「结果属谁」不可分，而 UI 侧并发需求本就一词一条在飞）。槽三态
 *   Empty→Pending→Ready→Empty 单向迁移，每步只由一侧写入（UI 写
 *   Empty→Pending 与 Ready→Empty，管道线程写 Pending→Ready），
 *   release/acquire 配对的单生产者单消费者格局，无锁成立；空转等待
 *   走 manual-reset 事件（扫前 Reset 消唤醒竞态，成文见线程主循环
 *   头注），忙等零开销。
 *
 *   **退出路径**（CLAUDE.md 常驻线程铁律）：Shutdown() 置退出标志 +
 *   敲事件唤醒线程；线程在等活处、每槽执行前后与每次 I/O 切片
 *   （≤200ms）检查退出标志，见标志即放弃在飞请求（CancelIo 收尾）、
 *   关管、出线程；Shutdown 以 4 秒 join + TerminateThread 兜底，
 *   全链事件驱动、无忙等。RsApp 主循环结束时调用一次。
 *
 * 连接模型：服务侧一次一个连接（SvcUiPipe.c 成文），实例忙时 CreateFile
 * 得 ERROR_PIPE_BUSY——按契约注释「主界面侧的退避重连是它的客户端单
 * 的事」，Connect 内做短窗口退避（WaitNamedPipe + 重试，总窗 2 秒，
 * 超出按服务不可达报错）。掉线发现于请求写读失败，下一请求先重连一次
 * 再发——用户无感知的自愈，不弹错误框骚扰。
 *
 * I/O 形：overlapped（FILE_FLAG_OVERLAPPED 开管）+ 单次响应总窗封顶
 * （3 秒）——同步形下服务端病态不回会把工作线程吊死（进而 Shutdown
 * 的 join 也吊死），overlapped 让「服务半死」退化成报错而非冻结。
 */

#include "GuiPipe.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <atomic>
#include <process.h>  /* _beginthreadex（CRT 每线程态的干净回收） */

namespace
{
    /* ================= 管道 I/O 层（仅管道线程触达） ================= */

    HANDLE gPipe    = NULL;
    HANDLE gIoEvent = NULL;   /* overlapped 完成事件（全生命周期一个） */

    constexpr DWORD kResponseTotalMs = 3000u;  /* 单次响应总窗 */
    constexpr DWORD kIoSliceMs       = 200u;   /* overlapped 等待切片（兼作退出检查节拍） */

    /* 契约管名零扩展 widestring 化（RsProto.h 头注：L"" 宽字面量在 gcc
     * 用户态是 32 位 wchar_t，违背固定宽度铁律；纯 ASCII 零扩展无损）。 */
    void WidenAscii(WCHAR* dst, size_t capChars, const char* src)
    {
        size_t i = 0;
        for (; src[i] != '\0' && i + 1 < capChars; ++i)
            dst[i] = (WCHAR)(unsigned char)src[i];
        dst[i] = L'\0';
    }

    void Disconnect()
    {
        if (gPipe != NULL)
        {
            CloseHandle(gPipe);
            gPipe = NULL;
        }
    }

    /* 连接管道：服务不可达/忙窗耗尽返回 false。成功时 gPipe 就位。
     * 退避窗口逐拍检查退出标志——服务离线时本窗全长 2 秒，Shutdown
     * 不等窗尽。 */
    bool Connect(const std::atomic<bool>* quit)
    {
        WCHAR wideName[128];
        WidenAscii(wideName, 128, RS_UI_PIPE_NAME);

        /* 退避窗口：8 次 × 250ms = 2 秒（契约注释「退避重连」的落点）——
         * 逐拍检查退出标志，Shutdown 不被整窗扣押（本线程专属执行，
         * 慢的是线程不是界面）。 */
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            if (quit->load(std::memory_order_acquire))
                return false;
            HANDLE h = CreateFileW(wideName, GENERIC_READ | GENERIC_WRITE,
                                   0, NULL, OPEN_EXISTING,
                                   FILE_FLAG_OVERLAPPED, NULL);
            if (h != INVALID_HANDLE_VALUE)
            {
                gPipe = h;
                return true;
            }
            DWORD err = GetLastError();
            if (err != ERROR_PIPE_BUSY)
                return false; /* 服务未起跑/管不存在：再试无益，一次即报 */
            if (!WaitNamedPipeW(wideName, 250))
            {
                if (GetLastError() != ERROR_SEM_TIMEOUT)
                    return false;
            }
        }
        return false;
    }

    /* overlapped 写整段。成功返回 true；失败/超时/退出 false。
     * 等待是事件+切片轮询：切片节拍上检查退出标志。 */
    bool WriteAll(const char* data, size_t len, const std::atomic<bool>* quit)
    {
        size_t off = 0;
        DWORD  waited = 0;
        while (off < len)
        {
            if (quit->load(std::memory_order_acquire))
                return false;
            OVERLAPPED ovl;
            std::memset(&ovl, 0, sizeof(ovl));
            ResetEvent(gIoEvent);
            ovl.hEvent = gIoEvent;

            DWORD written = 0;
            if (WriteFile(gPipe, data + off, (DWORD)(len - off), &written, &ovl))
            {
                off += written;
                continue;
            }
            if (GetLastError() != ERROR_IO_PENDING)
                return false;
            for (;;)
            {
                DWORD rc = WaitForSingleObject(gIoEvent, kIoSliceMs);
                if (rc == WAIT_OBJECT_0)
                {
                    if (!GetOverlappedResult(gPipe, &ovl, &written, FALSE))
                        return false;
                    off += written;
                    break;
                }
                if (rc != WAIT_TIMEOUT)
                    return false;
                if (quit->load(std::memory_order_acquire))
                {
                    CancelIo(gPipe);
                    DWORD dummy = 0;
                    (void)GetOverlappedResult(gPipe, &ovl, &dummy, TRUE);
                    return false;
                }
                waited += kIoSliceMs;
                if (waited >= kResponseTotalMs)
                {
                    CancelIo(gPipe);
                    DWORD dummy = 0;
                    (void)GetOverlappedResult(gPipe, &ovl, &dummy, TRUE);
                    return false;
                }
            }
        }
        return true;
    }

    /* overlapped 读一段（最多 cap 字节），返回字节数；0=对端断开/超时/错/
     * 退出。服务是 PIPE_TYPE_BYTE 流管——读到多少算多少，行切在累计层做。 */
    size_t ReadSome(char* buf, size_t cap, DWORD* ioErrOut,
                    const std::atomic<bool>* quit)
    {
        OVERLAPPED ovl;
        std::memset(&ovl, 0, sizeof(ovl));
        ResetEvent(gIoEvent);
        ovl.hEvent = gIoEvent;

        DWORD bytes = 0;
        if (ReadFile(gPipe, buf, (DWORD)cap, &bytes, &ovl))
        {
            return bytes;
        }
        DWORD err = GetLastError();
        if (err == ERROR_MORE_DATA)
        {
            /* 字节流管不会有 MORE_DATA（那是消息模式的旗号），防御分支 */
            return bytes;
        }
        if (err != ERROR_IO_PENDING)
        {
            if (ioErrOut != NULL) *ioErrOut = err;
            return 0;
        }
        DWORD waited = 0;
        for (;;)
        {
            DWORD rc = WaitForSingleObject(gIoEvent, kIoSliceMs);
            if (rc == WAIT_OBJECT_0)
            {
                if (!GetOverlappedResult(gPipe, &ovl, &bytes, FALSE))
                    return 0;
                return bytes; /* 0 字节 = EOF（对端 DisconnectNamedPipe） */
            }
            if (rc != WAIT_TIMEOUT)
                return 0;
            if (quit->load(std::memory_order_acquire))
            {
                CancelIo(gPipe);
                DWORD dummy = 0;
                (void)GetOverlappedResult(gPipe, &ovl, &dummy, TRUE);
                if (ioErrOut != NULL) *ioErrOut = ERROR_OPERATION_ABORTED;
                return 0;
            }
            waited += kIoSliceMs;
            if (waited >= kResponseTotalMs)
            {
                CancelIo(gPipe);
                DWORD dummy = 0;
                (void)GetOverlappedResult(gPipe, &ovl, &dummy, TRUE);
                if (ioErrOut != NULL) *ioErrOut = ERROR_TIMEOUT;
                return 0;
            }
        }
    }

    /* ------------------------------------------------------------------
     * 请求核心：发一行请求、收一段响应（END 终行符前的所有行）。
     * retrying=true 表示已经重连过一次，不再递归。
     * 返回 false 时 error 有文；true 时 lines 为响应行（不含 END）。
     * 仅管道线程调用。
     * ------------------------------------------------------------------ */
    bool RequestCore(const char* request, std::vector<std::string>* lines,
                     std::string* error, bool retrying,
                     const std::atomic<bool>* quit)
    {
        if (quit->load(std::memory_order_acquire))
        {
            *error = "已中止（gui 退出）";
            return false;
        }
        if (gPipe == NULL && !Connect(quit))
        {
            if (quit->load(std::memory_order_acquire))
                *error = "已中止（gui 退出）";
            else
                *error = "服务不可达（\\\\.\\pipe\\RingSealUi 连接失败——服务未起跑？）";
            return false;
        }

        /* 发请求行（契约：\n 结尾，一行一条） */
        char reqLine[4200];
        size_t reqLen = std::strlen(request);
        if (reqLen + 2 >= sizeof(reqLine))
        {
            *error = "请求行超长";
            return false;
        }
        std::memcpy(reqLine, request, reqLen);
        reqLine[reqLen] = '\n';
        reqLine[reqLen + 1] = '\0';

        if (!WriteAll(reqLine, reqLen + 1, quit))
        {
            Disconnect();
            if (quit->load(std::memory_order_acquire))
            {
                *error = "已中止（gui 退出）";
                return false;
            }
            if (!retrying)
                return RequestCore(request, lines, error, true, quit);
            *error = "写入请求失败（连接中断）";
            return false;
        }

        /* 收响应：累计缓冲按 \n 切行，见到独立 END 行即齐。
         * 响应行上限与契约两侧同口径（行缓冲 4KB）；累计上限按最重响应
         * （LOG 256 条 × 每行 ~1.2KB ≈ 310KB）放宽到 512KB——恶意/病态
         * 服务端无限灌水时客户端必须有顶。 */
        std::string accum;
        accum.reserve(4096);
        lines->clear();
        bool complete = false;
        constexpr size_t kAccumCap = 512 * 1024;

        while (!complete)
        {
            char chunk[2048];
            DWORD ioErr = 0;
            size_t got = ReadSome(chunk, sizeof(chunk), &ioErr, quit);
            if (got == 0)
            {
                /* 记性质再断管重试：递归重连成功但重试仍失败时，错误
                 * 应反映本帧真因（超时/断连），不被泛化的连接文案覆盖 */
                bool wasTimeout = (ioErr == ERROR_TIMEOUT);
                Disconnect();
                if (quit->load(std::memory_order_acquire) || ioErr == ERROR_OPERATION_ABORTED)
                {
                    *error = "已中止（gui 退出）";
                    return false;
                }
                if (!retrying)
                    return RequestCore(request, lines, error, true, quit);
                if (wasTimeout)
                    *error = "响应超时（服务 3 秒未回完一段响应）";
                else
                    *error = "读取响应失败（连接中断）";
                return false;
            }
            accum.append(chunk, got);
            if (accum.size() > kAccumCap)
            {
                Disconnect();
                *error = "响应超长（协议病态）";
                return false;
            }

            /* 切行：accum 里每出现一个 \n 出一行 */
            for (;;)
            {
                size_t nl = accum.find('\n');
                if (nl == std::string::npos)
                    break;
                std::string line = accum.substr(0, nl);
                accum.erase(0, nl + 1);
                if (!line.empty() && line[line.size() - 1] == '\r')
                    line.erase(line.size() - 1); /* \r\n 宽容（与服务端同向） */
                if (line == "END")
                {
                    complete = true;
                    break;
                }
                if (!line.empty())
                    lines->push_back(line);
            }
        }
        return true;
    }

    /* TAB 切分（契约：参数 TAB 分隔，无转义层——字段内不出现 \t，切分
     * 即语义，无需引号/反转义）。 */
    std::vector<std::string> SplitTabs(const std::string& line)
    {
        std::vector<std::string> out;
        size_t start = 0;
        for (;;)
        {
            size_t tab = line.find('\t', start);
            if (tab == std::string::npos)
            {
                out.push_back(line.substr(start));
                break;
            }
            out.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        return out;
    }

    /* 解析 u64；*ok 是累积语义——本字段失败置 false，成功不动（调用方
     * 跨多个字段串联时一次初始化、逐字段传递，任一失败即粘性 false）。 */
    RS_U64 ParseU64(const std::string& s, bool* ok)
    {
        if (s.empty())
        {
            *ok = false;
            return 0;
        }
        char* end = NULL;
        unsigned long long v = std::strtoull(s.c_str(), &end, 10);
        if (end == s.c_str() || *end != '\0')
        {
            *ok = false;
            return 0;
        }
        return (RS_U64)v;
    }

    /* ERR 行提取原因：ERR<TAB>原因 → 原因；裸 ERR → 泛化文案。 */
    std::string ErrReason(const std::vector<std::string>& lines)
    {
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (lines[i].compare(0, 4, "ERR\t") == 0)
                return lines[i].substr(4);
            if (lines[i] == "ERR")
                return "服务端拒绝（ERR）";
        }
        return "";
    }

    bool HasErr(const std::vector<std::string>& lines)
    {
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (lines[i] == "ERR" || lines[i].compare(0, 4, "ERR\t") == 0)
                return true;
        }
        return false;
    }

    bool HasOk(const std::vector<std::string>& lines)
    {
        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (lines[i] == "OK")
                return true;
        }
        return false;
    }

    /* ================= 请求词法层（仅管道线程触达） =================
     * 逐词把响应行解析进结果结构——与 #10 同一份词法逻辑，只是执行
     * 现场从 UI 线程移到了管道线程（issue #36 的唯一语义变更点）。 */

    void FillStatusResult(const std::vector<std::string>& lines, GuiPipe::StatusResult* r)
    {
        /* 契约：一行 running<TAB>driverConnected<TAB>rulesCount<TAB>fileAsks
         * <TAB>fileBlocked<TAB>netAsks<TAB>netBlocked */
        if (lines.empty())
        {
            r->error = "STATUS 响应为空（协议病态）";
            return;
        }
        std::vector<std::string> f = SplitTabs(lines[0]);
        if (f.size() < 7)
        {
            r->error = "STATUS 响应字段不足（协议病态）";
            return;
        }
        bool ok = true;
        (void)ParseU64(f[0], &ok); /* running：能应答即在跑，值不消费 */
        RS_U64 driverConn = ParseU64(f[1], &ok);
        RS_U64 rulesCount = ParseU64(f[2], &ok);
        RS_U64 fileAsks   = ParseU64(f[3], &ok);
        RS_U64 fileBlocked= ParseU64(f[4], &ok);
        RS_U64 netAsks    = ParseU64(f[5], &ok);
        RS_U64 netBlocked = ParseU64(f[6], &ok);
        if (!ok)
        {
            r->error = "STATUS 数字字段解析失败（协议病态）";
            return;
        }
        r->ok = true;
        r->driverConnected = driverConn != 0;
        r->rulesCount  = (RS_U32)rulesCount;
        r->fileAsks    = fileAsks;
        r->fileBlocked = fileBlocked;
        r->netAsks     = netAsks;
        r->netBlocked  = netBlocked;
    }

    void FillRulesResult(const std::vector<std::string>& lines, GuiPipe::RulesResult* r)
    {
        if (HasErr(lines))
        {
            r->error = ErrReason(lines);
            return;
        }
        /* 契约：每行 serial<TAB>action<TAB>kind<TAB>process<TAB>target<TAB>flags */
        for (size_t i = 0; i < lines.size(); ++i)
        {
            std::vector<std::string> f = SplitTabs(lines[i]);
            if (f.size() < 6)
                continue; /* 病态行跳过——部分呈现优于整面报错 */
            bool ok = true;
            GuiPipe::RuleRow row;
            row.serial = ParseU64(f[0], &ok);
            row.action = (RS_U32)ParseU64(f[1], &ok);
            row.kind   = (RS_U32)ParseU64(f[2], &ok);
            row.process = f[3];
            row.target  = f[4];
            row.flags  = (RS_U32)ParseU64(f[5], &ok);
            if (!ok)
                continue;
            r->rows.push_back(row);
        }
        r->ok = true;
    }

    void FillLogsResult(const std::vector<std::string>& lines, GuiPipe::LogsResult* r)
    {
        if (HasErr(lines))
        {
            r->error = ErrReason(lines);
            return;
        }
        /* 契约：serial<TAB>time<TAB>pid<TAB>kind<TAB>op<TAB>action<TAB>
         * process<TAB>target（字段序同 RS_KERNEL_LOG 声明序） */
        for (size_t i = 0; i < lines.size(); ++i)
        {
            std::vector<std::string> f = SplitTabs(lines[i]);
            if (f.size() < 8)
                continue;
            bool ok = true;
            GuiPipe::LogRow row;
            row.serial = ParseU64(f[0], &ok);
            row.time   = ParseU64(f[1], &ok);
            row.pid    = (RS_U32)ParseU64(f[2], &ok);
            row.kind   = (RS_U32)ParseU64(f[3], &ok);
            row.op     = (RS_U32)ParseU64(f[4], &ok);
            row.action = (RS_U32)ParseU64(f[5], &ok);
            row.process = f[6];
            row.target  = f[7];
            if (!ok)
                continue;
            r->rows.push_back(row);
        }
        r->ok = true;
    }

    /* OK/ERR 型应答通用提取：ok=true 仅当见 OK 且无 ERR。 */
    void FillSimpleResult(const std::vector<std::string>& lines, GuiPipe::SimpleResult* r)
    {
        if (HasErr(lines) || !HasOk(lines))
        {
            r->error = HasErr(lines) ? ErrReason(lines) : "响应缺 OK（协议病态）";
            return;
        }
        r->ok = true;
    }

    /* CLIP_LOG 应答（issue #40）：每行 time<TAB>type<TAB>process<TAB>pid。
     * 病态行跳过——部分呈现优于整面报错（与 RULES/LOG 同取舍）。 */
    void FillClipLogResult(const std::vector<std::string>& lines, GuiPipe::ClipLogResult* r)
    {
        if (HasErr(lines))
        {
            r->error = ErrReason(lines);
            return;
        }
        for (size_t i = 0; i < lines.size(); ++i)
        {
            std::vector<std::string> f = SplitTabs(lines[i]);
            if (f.size() < 4)
                continue;
            bool ok = true;
            GuiPipe::ClipLogRow row;
            row.time = ParseU64(f[0], &ok);
            if (f[1] == "writer")
                row.isCtrlV = false;
            else if (f[1] == "ctrlv")
                row.isCtrlV = true;
            else
                ok = false; /* 类型词病态——本行不可信 */
            row.process = f[2];
            row.pid = (RS_U32)ParseU64(f[3], &ok);
            if (!ok)
                continue;
            r->rows.push_back(row);
        }
        r->ok = true;
    }

    /* CLIP_VIEW 应答（issue #40）：每行 idx<TAB>time<TAB>process。 */
    void FillClipViewResult(const std::vector<std::string>& lines, GuiPipe::ClipViewResult* r)
    {
        if (HasErr(lines))
        {
            r->error = ErrReason(lines);
            return;
        }
        for (size_t i = 0; i < lines.size(); ++i)
        {
            std::vector<std::string> f = SplitTabs(lines[i]);
            if (f.size() < 3)
                continue;
            bool ok = true;
            GuiPipe::ClipViewRow row;
            row.idx  = (RS_U32)ParseU64(f[0], &ok);
            row.time = ParseU64(f[1], &ok);
            row.writer = f[2];
            if (!ok)
                continue;
            r->rows.push_back(row);
        }
        r->ok = true;
    }

    /* ================= 工作包与线程交接层 =================
     *
     * 交接模型（成文，issue #36）：**一词一专槽**——每个请求词型
     * （STATUS/RULES/LOG/增删/剪贴板…）占一个固定槽位，槽序号即词型
     * 枚举值。不做共享环形队列：环形槽在跨回绕时会撞槽（两个不同词型
     * 的请求同槽异刻，Poll 侧无法区分完成标志属谁），而 UI 侧的并发
     * 需求本就一词最多一条在飞（同词型重复发起由调用方在飞位把住），
     * 专槽模型把「结果属谁」的问题在结构上就消掉了。
     *
     * 槽生命周期三态（state 原子，release 写 / acquire 读配对）：
     *   Empty    —— 空闲，UI 线程可填；
     *   Pending  —— UI 已填好输入，等管道线程执行；
     *   Ready    —— 管道线程执行完、输出就位，等 UI 取走。
     * 迁移路径严格单向：Empty→Pending（UI 写）、Pending→Ready（管道
     * 线程写）、Ready→Empty（UI 取走后写）。每态只由一侧写入——无
     * 锁成立的标准单生产者单消费者格局（一词型一生产者）。
     *
     * 串行保证：管道线程同一时刻只执行一个请求（扫槽逐个来），与服务
     * 端「一次一个连接」模型天然咬合；多词型并发入队时按槽序号顺序
     * 执行，后到先得的插队不存在。 */
    enum class ReqKind
    {
        Status = 0,
        Rules,
        Logs,
        AddRule,
        DeleteRule,
        SetClip,
        QueryClip,
        ClipLog,          /* issue #40：剪贴板访问记录拉取 */
        ClipView,         /* issue #40：内建剪贴板槽位拉取 */
        Count,            /* 槽数（枚举末位哨兵） */
    };

    enum class SlotState
    {
        Empty   = 0,
        Pending = 1,
        Ready   = 2,
    };

    /* 工作包：输入字段只准在 Empty 态写（写完置 Pending 才对手可见）；
     * 输出字段只准在 Pending 态写、Ready 态读、回到 Empty 后可覆写。 */
    struct WorkItem
    {
        std::atomic<int> state{ (int)SlotState::Empty };
        ReqKind kind = ReqKind::Status;

        /* ---- 输入（UI 线程在 Empty 态写）---- */
        char request[4200] = "";   /* 完整请求行（不含 \n） */

        /* ---- 输出（管道线程在 Pending 态写，UI 在 Ready 态读）----
         * 按词型备齐各型结果槽——结构带 std::vector/string，不做 union
         * 复用（槽就几个，内存不敏感，手动生命周期管理是埋雷）。 */
        GuiPipe::StatusResult   status;
        GuiPipe::RulesResult    rules;
        GuiPipe::LogsResult     logs;
        GuiPipe::SimpleResult   simple;
        GuiPipe::ClipLogResult  clipLog;
        GuiPipe::ClipViewResult clipView;
    };

    constexpr int kSlotCount = (int)ReqKind::Count;

    WorkItem gSlots[kSlotCount];

    HANDLE gWakeEvent = NULL;        /* 入队/退出唤醒（manual-reset，扫槽
                                        前显式 Reset——竞态消法见线程主循环） */
    HANDLE gPipeThread = NULL;
    std::atomic<bool> gQuit{ false };
    std::atomic<bool> gThreadStarted{ false };
    std::atomic<bool> gLastOk{ false };

    /* 逐槽执行：连接（按需）+ 写请求 + 读响应 + 按词型词法解析进输出槽
     * （词法层与 #10 同一份逻辑，执行现场在管道线程）。 */
    void ExecuteSlot(WorkItem& item)
    {
        std::vector<std::string> lines;
        std::string error;
        bool ok = RequestCore(item.request, &lines, &error, false, &gQuit);
        gLastOk.store(ok, std::memory_order_release);
        if (!ok)
        {
            /* 传输层失败：错误文进各型结果槽（按词型） */
            switch (item.kind)
            {
            case ReqKind::Status:    item.status.error   = error; break;
            case ReqKind::Rules:     item.rules.error    = error; break;
            case ReqKind::Logs:      item.logs.error     = error; break;
            case ReqKind::ClipLog:   item.clipLog.error  = error; break;
            case ReqKind::ClipView:  item.clipView.error = error; break;
            default:                 item.simple.error   = error; break;
            }
            return;
        }
        switch (item.kind)
        {
        case ReqKind::Status:
            FillStatusResult(lines, &item.status);
            break;
        case ReqKind::Rules:
            FillRulesResult(lines, &item.rules);
            break;
        case ReqKind::Logs:
            FillLogsResult(lines, &item.logs);
            break;
        case ReqKind::AddRule:
        case ReqKind::DeleteRule:
            FillSimpleResult(lines, &item.simple);
            break;
        case ReqKind::SetClip:
            FillSimpleResult(lines, &item.simple);
            if (item.simple.ok)
            {
                /* SetClip 的成功语义带 echo：clipOn 由请求参数推
                 * （服务回 OK 即接管成——与 #10 同步版同语义） */
                item.simple.clipOn =
                    (std::strstr(item.request, "CLIP\ton") != NULL) ? 1 : 0;
            }
            break;
        case ReqKind::QueryClip:
            /* 契约：status 一行 1|0（1=接管开） */
            if (!lines.empty() && (lines[0] == "1" || lines[0] == "0"))
            {
                item.simple.ok = true;
                item.simple.clipOn = (lines[0] == "1") ? 1 : 0;
            }
            else
            {
                item.simple.error = HasErr(lines) ? ErrReason(lines)
                                                  : "CLIP status 应答病态";
            }
            break;
        case ReqKind::ClipLog:
            FillClipLogResult(lines, &item.clipLog);
            break;
        case ReqKind::ClipView:
            FillClipViewResult(lines, &item.clipView);
            break;
        default:
            break;
        }
    }

    /* 管道线程主循环：扫槽执行 → 全空则事件等待。退出检查点在等活处、
     * 每槽执行前后与 I/O 切片节拍上（WriteAll/ReadSome 内）。
     *
     * 线程用 _beginthreadex 而非 CreateThread：线程体内走 CRT（strtoull
     * 的 errno、STL 分配的 CRT 堆元数据），_beginthreadex 保证 CRT
     * 每线程态（errno 链等）随线程退出干净回收——常驻线程铁律的
     * 「明确退出路径」含这层。
     *
     * 唤醒竞态的消法（manual-reset 事件 + 扫前 Reset）：扫槽前先
     * ResetEvent，再扫一轮——扫到的 Pending 当场执行；扫完确认全空
     * 才睡。UI 置 Pending 后 SetEvent：若线程正在执行其他槽，执行完
     * 回来下一轮扫槽必见新 Pending（先 Reset 再扫描，置位发生在扫描
     * 前的也已被扫描覆盖）；若线程正睡在事件上，SetEvent 即唤醒。
     * 唯一残余窗口是「扫描后、入睡前」的置位——事件已被 Set 因而
     * WaitForSingleObject 立即返回，不睡死。100ms 切片是兜底自纠，
     * 正常路径全靠事件驱动。 */
    unsigned __stdcall PipeThreadMain(void*)
    {
        if (gIoEvent == NULL)
            gIoEvent = CreateEventW(NULL, TRUE, FALSE, NULL);

        while (!gQuit.load(std::memory_order_acquire))
        {
            if (gWakeEvent != NULL)
                ResetEvent(gWakeEvent);

            bool didWork = false;
            for (int i = 0; i < kSlotCount; ++i)
            {
                WorkItem& item = gSlots[i];
                int st = item.state.load(std::memory_order_acquire);
                if (st != (int)SlotState::Pending)
                    continue;

                ExecuteSlot(item);

                /* 交接：release 置 Ready——输出字段的先写后读由它保证 */
                item.state.store((int)SlotState::Ready, std::memory_order_release);
                didWork = true;

                if (gQuit.load(std::memory_order_acquire))
                    break;
            }

            if (gQuit.load(std::memory_order_acquire))
                break;

            if (!didWork)
            {
                /* 全空：事件驱动等活（100ms 切片兜底，正常由 SetEvent 唤醒） */
                WaitForSingleObject(gWakeEvent, 100);
            }
        }

        Disconnect();
        return 0;
    }

    void EnsureThread()
    {
        bool expected = false;
        if (!gThreadStarted.compare_exchange_strong(expected, true,
                                                    std::memory_order_acq_rel))
            return; /* 已起跑（单 UI 线程调用，无并发起跑窗） */
        if (gWakeEvent == NULL)
            gWakeEvent = CreateEventW(NULL, TRUE, FALSE, NULL); /* manual-reset */
        gQuit.store(false, std::memory_order_release);
        gPipeThread = (HANDLE)_beginthreadex(NULL, 0, &PipeThreadMain, NULL, 0, NULL);
        if (gPipeThread == NULL)
        {
            /* 线程起跑失败：后续 Submit 全部立即报连接错（UI 不崩）；
             * 标志留下不再重试——起跑失败是进程级病态，重试无益 */
            return;
        }
    }

    /* 入队：填输入槽并置 Pending，敲醒管道线程。成功返回槽序号
     * （即词型值）；槽被占（前次同词型请求还没被取走）返回 -1。
     * 次序铁律：字段先填、状态后翻——翻状态是 release 发布点，
     * 管道线程 acquire 读到 Pending 时输入字段必然已就位。 */
    int Enqueue(ReqKind kind, const char* request)
    {
        int idx = (int)kind;
        if (idx < 0 || idx >= kSlotCount)
            return -1;
        WorkItem& item = gSlots[idx];

        /* Empty 才准填：非 Empty 说明上一发同词型请求还在飞/没取走
         * （调用方在飞位把守正常不会到这——这里是防呆兜底） */
        if (item.state.load(std::memory_order_acquire) != (int)SlotState::Empty)
            return -1;

        item.kind = kind;
        std::snprintf(item.request, sizeof(item.request), "%s", request);
        /* 清输出槽：上轮残留不串味（结构类型自带赋值清面） */
        item.status   = GuiPipe::StatusResult();
        item.rules    = GuiPipe::RulesResult();
        item.logs     = GuiPipe::LogsResult();
        item.simple   = GuiPipe::SimpleResult();
        item.clipLog  = GuiPipe::ClipLogResult();
        item.clipView = GuiPipe::ClipViewResult();

        /* release 置 Pending：输入字段先写后读由它保证 */
        item.state.store((int)SlotState::Pending, std::memory_order_release);
        if (gWakeEvent != NULL)
            SetEvent(gWakeEvent);
        return idx;
    }
}

/* ================= 公共 API（UI 线程调用） ================= */

GuiPipe::PendingResult GuiPipe::SubmitRequest(int kind, const char* request)
{
    PendingResult p;
    EnsureThread();
    if (gPipeThread == NULL)
    {
        /* 线程没跑起来：做成「立即就绪的失败结果」——调用方 Poll
         * 一次即拿到错误，UI 错误面与正常失败同路径呈现 */
        p.slot = -2;
        return p;
    }
    p.slot = Enqueue((ReqKind)kind, request);
    return p;
}

bool GuiPipe::PollReady(PendingResult p)
{
    if (p.slot == -2)
        return true; /* 起跑失败的伪槽：立即就绪（TakeXxx 出错误文） */
    if (p.slot < 0 || p.slot >= kSlotCount)
        return false;
    return gSlots[p.slot].state.load(std::memory_order_acquire) == (int)SlotState::Ready;
}

void GuiPipe::ReleaseSlot(PendingResult p)
{
    /* Ready→Empty 的迁移属 UI 线程独占——取走结果后调用（或 Take 内部
     * 已含此动作时无需再调）。显式留在面内是防呆锚：忘还槽的调用方
     * 会让同词型的后续 Submit 永远拒收，错误显形而非静默。 */
    if (p.slot >= 0 && p.slot < kSlotCount)
    {
        WorkItem& item = gSlots[p.slot];
        if (item.state.load(std::memory_order_acquire) == (int)SlotState::Ready)
            item.state.store((int)SlotState::Empty, std::memory_order_release);
    }
}

void GuiPipe::Shutdown()
{
    if (!gThreadStarted.load(std::memory_order_acquire))
        return;
    gQuit.store(true, std::memory_order_release);
    if (gWakeEvent != NULL)
        SetEvent(gWakeEvent);
    if (gPipeThread != NULL)
    {
        /* join 兜底 4 秒：退出标志在 I/O 切片节拍（≤200ms）上生效，
         * 加上 CancelIo 的收尾，正常路径远小于此窗；超时仍不死按
         * TerminateThread 收尾——退出末态的强制终止没有用户数据可损
         * （管道句柄随进程收场）。 */
        DWORD rc = WaitForSingleObject(gPipeThread, 4000);
        if (rc == WAIT_TIMEOUT)
            TerminateThread(gPipeThread, 0);
        CloseHandle(gPipeThread);
        gPipeThread = NULL;
    }
    if (gIoEvent != NULL)
    {
        CloseHandle(gIoEvent);
        gIoEvent = NULL;
    }
    if (gWakeEvent != NULL)
    {
        CloseHandle(gWakeEvent);
        gWakeEvent = NULL;
    }
    gThreadStarted.store(false, std::memory_order_release);
}

bool GuiPipe::LastRequestOk()
{
    return gLastOk.load(std::memory_order_acquire);
}

/* ---- 逐词提交面：请求行拼装在 UI 线程（参数校验本地化，与 #10 同
 * 口径——含 \t/\n 的输入到不了管道层），传输与解析在管道线程。 ---- */

GuiPipe::PendingResult GuiPipe::SubmitFetchStatus()
{
    return SubmitRequest((int)ReqKind::Status, "STATUS");
}

GuiPipe::PendingResult GuiPipe::SubmitFetchRules()
{
    return SubmitRequest((int)ReqKind::Rules, "RULES");
}

GuiPipe::PendingResult GuiPipe::SubmitFetchLogs(unsigned count)
{
    if (count > 256u)
        count = 256u; /* 契约上限 256（RsProto.h LOG 词条成文） */
    if (count == 0u)
        count = 50u;  /* 契约缺省 */
    char req[32];
    std::snprintf(req, sizeof(req), "LOG\t%u", count);
    return SubmitRequest((int)ReqKind::Logs, req);
}

GuiPipe::PendingResult GuiPipe::SubmitAddRule(RS_U32 action, RS_U32 kind,
                                              const char* processUtf8, const char* targetUtf8,
                                              RS_U32 flags)
{
    const char* verb = NULL;
    switch (action)
    {
    case RS_ACTION_ALLOW: verb = "ALLOW"; break;
    case RS_ACTION_BLOCK: verb = "BLOCK"; break;
    case RS_ACTION_ASK:   verb = "ASK";   break;
    default:
        return PendingResult(); /* 非法动作——调用方表单侧先拒，到不了这 */
    }
    const char* kindWord = (kind == RS_KIND_NET) ? "net" : "file";
    const char* flagWord = "";
    if (flags == RS_RULE_PREFIX)
        flagWord = "\tprefix";
    else if (flags == RS_RULE_WILDCARD)
        flagWord = "\twildcard";

    /* 契约：ALLOW<TAB>file|net<TAB>进程<TAB>目标[TAB>prefix|wildcard]
     * （BLOCK/ASK 同形）。字段无转义层——含 \t/\n 的输入到不了这里
     * （表单侧先拒），本层防御性再查一遍：宁可错拒不可破协议。 */
    if (processUtf8 == NULL || targetUtf8 == NULL ||
        processUtf8[0] == '\0' || targetUtf8[0] == '\0' ||
        std::strchr(processUtf8, '\t') != NULL || std::strchr(targetUtf8, '\t') != NULL ||
        std::strchr(processUtf8, '\n') != NULL || std::strchr(targetUtf8, '\n') != NULL)
    {
        return PendingResult();
    }

    char req[4096];
    std::snprintf(req, sizeof(req), "%s\t%s\t%s\t%s%s",
                  verb, kindWord, processUtf8, targetUtf8, flagWord);
    return SubmitRequest((int)ReqKind::AddRule, req);
}

GuiPipe::PendingResult GuiPipe::SubmitDeleteRule(RS_U64 serial)
{
    char req[64];
    std::snprintf(req, sizeof(req), "DEL\t%llu", (unsigned long long)serial);
    return SubmitRequest((int)ReqKind::DeleteRule, req);
}

GuiPipe::PendingResult GuiPipe::SubmitSetClip(bool on)
{
    return SubmitRequest((int)ReqKind::SetClip, on ? "CLIP\ton" : "CLIP\toff");
}

GuiPipe::PendingResult GuiPipe::SubmitQueryClip()
{
    return SubmitRequest((int)ReqKind::QueryClip, "CLIP\tstatus");
}

GuiPipe::PendingResult GuiPipe::SubmitFetchClipLog(unsigned count)
{
    if (count > 256u)
        count = 256u; /* 契约上限（CLIP_LOG 与 LOG 同口径，RsProto.h 成文） */
    if (count == 0u)
        count = 50u;  /* 契约缺省 */
    char req[40];
    std::snprintf(req, sizeof(req), "CLIP_LOG\t%u", count);
    return SubmitRequest((int)ReqKind::ClipLog, req);
}

GuiPipe::PendingResult GuiPipe::SubmitFetchClipView()
{
    return SubmitRequest((int)ReqKind::ClipView, "CLIP_VIEW");
}

/* ---- 结果取回面（UI 线程，Poll Ready 后调用）----
 * 每个 Take 的语义是「拷贝结果出槽 + 还槽（Ready→Empty）」——调用
 * 方无需再显式 ReleaseSlot；槽一空，同词型的下一发即可入队。 */

GuiPipe::StatusResult GuiPipe::TakeStatus(PendingResult p)
{
    if (p.slot == -2)
    {
        StatusResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        StatusResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    StatusResult r = gSlots[p.slot].status;
    ReleaseSlot(p);
    return r;
}

GuiPipe::RulesResult GuiPipe::TakeRules(PendingResult p)
{
    if (p.slot == -2)
    {
        RulesResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        RulesResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    RulesResult r = gSlots[p.slot].rules;
    ReleaseSlot(p);
    return r;
}

GuiPipe::LogsResult GuiPipe::TakeLogs(PendingResult p)
{
    if (p.slot == -2)
    {
        LogsResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        LogsResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    LogsResult r = gSlots[p.slot].logs;
    ReleaseSlot(p);
    return r;
}

GuiPipe::SimpleResult GuiPipe::TakeSimple(PendingResult p)
{
    if (p.slot == -2)
    {
        SimpleResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        SimpleResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    SimpleResult r = gSlots[p.slot].simple;
    ReleaseSlot(p);
    return r;
}

GuiPipe::ClipLogResult GuiPipe::TakeClipLog(PendingResult p)
{
    if (p.slot == -2)
    {
        ClipLogResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        ClipLogResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    ClipLogResult r = gSlots[p.slot].clipLog;
    ReleaseSlot(p);
    return r;
}

GuiPipe::ClipViewResult GuiPipe::TakeClipView(PendingResult p)
{
    if (p.slot == -2)
    {
        ClipViewResult r;
        r.error = "管道线程未起跑（进程资源枯竭）";
        return r;
    }
    if (p.slot < 0 || p.slot >= kSlotCount)
    {
        ClipViewResult r;
        r.error = "请求未入队（同词型前发未取走）";
        return r;
    }
    ClipViewResult r = gSlots[p.slot].clipView;
    ReleaseSlot(p);
    return r;
}
