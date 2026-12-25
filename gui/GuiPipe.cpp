/*
 * GuiPipe.cpp — \\.\pipe\RingSealUi 行协议客户端（主界面侧，issue #10）。
 *
 * 契约成文于 common/RsProto.h 尾部「UI 管道行协议」一节——本文件照它
 * 实现客户端，两端一份契约：UTF-8 文本行 \n 结尾，一行一条请求，响应
 * 多行文本以单独一行 END 收尾，参数 TAB 分隔。
 *
 * 线程模型（成文）：**UI 线程独占调用**——行协议是同步请求/响应，gui
 * 的用法（点按钮刷新 / 后台心跳间隔秒级）每次往返毫秒级（服务端解析
 * 是内存操作 + 至多一次内核 STATS 往返），不值得为它开工作线程与
 * 跨线程派发；请求期间 UI 帧停在当帧，与点击语义一致（点了就等结果）。
 *
 * 连接模型：服务侧一次一个连接（SvcUiPipe.c 成文），实例忙时 CreateFile
 * 得 ERROR_PIPE_BUSY——按契约注释「主界面侧的退避重连是它的客户端单
 * 的事」，Connect 内做短窗口退避（WaitNamedPipe + 重试，总窗 2 秒，
 * 超出按服务不可达报错）。掉线发现于请求写读失败，下一请求先重连一次
 * 再发——用户无感知的自愈，不弹错误框骚扰。
 *
 * I/O 形：overlapped（FILE_FLAG_OVERLAPPED 开管）+ 单次响应总窗封顶
 * （3 秒）——同步形下服务端病态不回会把 UI 线程吊死，overlapped 让
 * 「服务半死」退化成报错而非界面冻结。
 */

#include "GuiPipe.h"

#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace
{
    HANDLE gPipe    = NULL;
    HANDLE gIoEvent = NULL;   /* overlapped 完成事件（全生命周期一个） */
    bool   gLastOk  = false;

    constexpr DWORD kResponseTotalMs = 3000u;  /* 单次响应总窗 */
    constexpr DWORD kIoSliceMs       = 200u;   /* overlapped 等待切片 */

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

    /* 连接管道：服务不可达/忙窗耗尽返回 false。成功时 gPipe 就位。 */
    bool Connect()
    {
        WCHAR wideName[128];
        WidenAscii(wideName, 128, RS_UI_PIPE_NAME);

        /* 退避窗口：8 次 × 250ms = 2 秒（契约注释「退避重连」的落点） */
        for (int attempt = 0; attempt < 8; ++attempt)
        {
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

    /* overlapped 写整段。成功返回 true；失败/超时 false 并断管。 */
    bool WriteAll(const char* data, size_t len)
    {
        size_t off = 0;
        DWORD  waited = 0;
        while (off < len)
        {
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

    /* overlapped 读一段（最多 cap 字节），返回字节数；0=对端断开/超时/错。
     * 服务是 PIPE_TYPE_BYTE 流管——读到多少算多少，行切在累计层做。 */
    size_t ReadSome(char* buf, size_t cap, DWORD* ioErrOut)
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
     * ------------------------------------------------------------------ */
    bool RequestCore(const char* request, std::vector<std::string>* lines,
                     std::string* error, bool retrying)
    {
        if (gPipe == NULL && !Connect())
        {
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

        if (!WriteAll(reqLine, reqLen + 1))
        {
            Disconnect();
            if (!retrying)
                return RequestCore(request, lines, error, true);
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
            size_t got = ReadSome(chunk, sizeof(chunk), &ioErr);
            if (got == 0)
            {
                /* 记性质再断管重试：递归重连成功但重试仍失败时，错误
                 * 应反映本帧真因（超时/断连），不被泛化的连接文案覆盖 */
                bool wasTimeout = (ioErr == ERROR_TIMEOUT);
                Disconnect();
                if (!retrying)
                    return RequestCore(request, lines, error, true);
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

    void EnsureEvent()
    {
        if (gIoEvent == NULL)
            gIoEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    }
}

/* ==================================================================== */

GuiPipe::StatusResult GuiPipe::FetchStatus()
{
    EnsureEvent();
    StatusResult r;
    std::vector<std::string> lines;
    if (!RequestCore("STATUS", &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    /* 契约：一行 running<TAB>driverConnected<TAB>rulesCount<TAB>fileAsks
     * <TAB>fileBlocked<TAB>netAsks<TAB>netBlocked */
    if (lines.empty())
    {
        r.error = "STATUS 响应为空（协议病态）";
        gLastOk = false;
        return r;
    }
    std::vector<std::string> f = SplitTabs(lines[0]);
    if (f.size() < 7)
    {
        r.error = "STATUS 响应字段不足（协议病态）";
        gLastOk = false;
        return r;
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
        r.error = "STATUS 数字字段解析失败（协议病态）";
        gLastOk = false;
        return r;
    }
    r.ok = true;
    r.driverConnected = driverConn != 0;
    r.rulesCount  = (RS_U32)rulesCount;
    r.fileAsks    = fileAsks;
    r.fileBlocked = fileBlocked;
    r.netAsks     = netAsks;
    r.netBlocked  = netBlocked;
    gLastOk = true;
    return r;
}

GuiPipe::RulesResult GuiPipe::FetchRules()
{
    EnsureEvent();
    RulesResult r;
    std::vector<std::string> lines;
    if (!RequestCore("RULES", &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    if (HasErr(lines))
    {
        r.error = ErrReason(lines);
        gLastOk = false;
        return r;
    }
    /* 契约：每行 serial<TAB>action<TAB>kind<TAB>process<TAB>target<TAB>flags */
    for (size_t i = 0; i < lines.size(); ++i)
    {
        std::vector<std::string> f = SplitTabs(lines[i]);
        if (f.size() < 6)
            continue; /* 病态行跳过——部分呈现优于整面报错 */
        bool ok = true;
        RuleRow row;
        row.serial = ParseU64(f[0], &ok);
        row.action = (RS_U32)ParseU64(f[1], &ok);
        row.kind   = (RS_U32)ParseU64(f[2], &ok);
        row.process = f[3];
        row.target  = f[4];
        row.flags  = (RS_U32)ParseU64(f[5], &ok);
        if (!ok)
            continue;
        r.rows.push_back(row);
    }
    r.ok = true;
    gLastOk = true;
    return r;
}

GuiPipe::LogsResult GuiPipe::FetchLogs(unsigned count)
{
    EnsureEvent();
    if (count > 256u)
        count = 256u; /* 契约上限 256（RsProto.h LOG 词条成文） */
    if (count == 0u)
        count = 50u;  /* 契约缺省 */

    char req[32];
    std::snprintf(req, sizeof(req), "LOG\t%u", count);

    LogsResult r;
    std::vector<std::string> lines;
    if (!RequestCore(req, &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    if (HasErr(lines))
    {
        r.error = ErrReason(lines);
        gLastOk = false;
        return r;
    }
    /* 契约：serial<TAB>time<TAB>pid<TAB>kind<TAB>op<TAB>action<TAB>
     * process<TAB>target（字段序同 RS_KERNEL_LOG 声明序） */
    for (size_t i = 0; i < lines.size(); ++i)
    {
        std::vector<std::string> f = SplitTabs(lines[i]);
        if (f.size() < 8)
            continue;
        bool ok = true;
        LogRow row;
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
        r.rows.push_back(row);
    }
    r.ok = true;
    gLastOk = true;
    return r;
}

GuiPipe::SimpleResult GuiPipe::AddRule(RS_U32 action, RS_U32 kind,
                                       const char* processUtf8, const char* targetUtf8,
                                       RS_U32 flags)
{
    EnsureEvent();
    SimpleResult r;

    const char* verb = NULL;
    switch (action)
    {
    case RS_ACTION_ALLOW: verb = "ALLOW"; break;
    case RS_ACTION_BLOCK: verb = "BLOCK"; break;
    case RS_ACTION_ASK:   verb = "ASK";   break;
    default:
        r.error = "非法动作";
        return r;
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
        r.error = "进程/目标含协议非法字符（TAB/换行）或为空";
        return r;
    }

    char req[4096];
    std::snprintf(req, sizeof(req), "%s\t%s\t%s\t%s%s",
                  verb, kindWord, processUtf8, targetUtf8, flagWord);

    std::vector<std::string> lines;
    if (!RequestCore(req, &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    if (HasErr(lines) || !HasOk(lines))
    {
        r.error = HasErr(lines) ? ErrReason(lines) : "响应缺 OK（协议病态）";
        gLastOk = false;
        return r;
    }
    r.ok = true;
    gLastOk = true;
    return r;
}

GuiPipe::SimpleResult GuiPipe::DeleteRule(RS_U64 serial)
{
    EnsureEvent();
    SimpleResult r;
    char req[64];
    std::snprintf(req, sizeof(req), "DEL\t%llu", (unsigned long long)serial);

    std::vector<std::string> lines;
    if (!RequestCore(req, &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    if (HasErr(lines) || !HasOk(lines))
    {
        r.error = HasErr(lines) ? ErrReason(lines) : "响应缺 OK（协议病态）";
        gLastOk = false;
        return r;
    }
    r.ok = true;
    gLastOk = true;
    return r;
}

GuiPipe::SimpleResult GuiPipe::SetClip(bool on)
{
    EnsureEvent();
    SimpleResult r;
    std::vector<std::string> lines;
    if (!RequestCore(on ? "CLIP\ton" : "CLIP\toff", &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    if (HasErr(lines) || !HasOk(lines))
    {
        r.error = HasErr(lines) ? ErrReason(lines) : "响应缺 OK（协议病态）";
        gLastOk = false;
        return r;
    }
    r.ok = true;
    r.clipOn = on ? 1 : 0;
    gLastOk = true;
    return r;
}

GuiPipe::SimpleResult GuiPipe::QueryClip()
{
    EnsureEvent();
    SimpleResult r;
    std::vector<std::string> lines;
    if (!RequestCore("CLIP\tstatus", &lines, &r.error, false))
    {
        gLastOk = false;
        return r;
    }
    /* 契约：status 一行 1|0（1=接管开） */
    if (!lines.empty() && (lines[0] == "1" || lines[0] == "0"))
    {
        r.ok = true;
        r.clipOn = (lines[0] == "1") ? 1 : 0;
        gLastOk = true;
        return r;
    }
    r.error = HasErr(lines) ? ErrReason(lines) : "CLIP status 应答病态";
    gLastOk = false;
    return r;
}

bool GuiPipe::LastRequestOk()
{
    return gLastOk;
}
