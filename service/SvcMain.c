/*
 * SvcMain.c — RingSealSvc.exe 入口与 SCM 骨架（issue #5）。
 *
 * 动词（main 解析，issue 明定）：
 *   RingSealSvc.exe install    — CreateService 注册（DEMAND_START 缺省；
 *                                驱动同款风格的 Parameters 注册表子键
 *                                由驱动安装面自备，服务侧不代写）
 *   RingSealSvc.exe uninstall  — DeleteService 摘除
 *   RingSealSvc.exe run        — 正常入口：SCM 拉起走 StartServiceCtrlDispatcher；
 *                                带 -console 走控制台直跑形态便于调试
 *                                （Ctrl-C / Ctrl-Break 收口，与服务停止同路径）
 *
 * 启动序（ServiceMain / 控制台直跑共用 SvcRunBody）：
 *   拼数据目录 → SvcRulesInit（加载 rules.tsv）→ SvcPopupInit →
 *   SvcClipStart（剪贴板看护线程，issue #6）→
 *   SvcDriverStart（连接驱动 + 收 ask 线程）→ SvcLogStart（拉日志线程）→
 *   SvcUiPipeStart（监听线程）→ 等 gStopEvent → 逆序收尾 join 全部线程
 *
 * 控制台直跑形态 print 到 stdout；服务形态无控制台，诊断全走 SvcLogEvent
 * 落 %ProgramData%\RingSeal\logs\。
 */

#include <stdio.h>
#include <string.h>
#include <wchar.h> /* wcscpy_s/wcscat_s 的文档头是 wchar.h——显式包含，
                     * 不依赖 windows.h 传递链（SDK 版本间传递性有差） */

#include "RsSvc.h"

/* RS_WCHAR（uint16_t）与 Windows WCHAR 同宽是两型互转强转的前提——
 * 契约层头注承诺恒 16 位，这里把承诺钉成编译期事实 */
typedef char RsWcharMustBe16Bits[(sizeof(RS_WCHAR) == sizeof(WCHAR)) ? 1 : -1];

HANDLE  gStopEvent        = NULL;
ULONG   gAskTimeoutMsSvc  = RS_POPUP_WAIT_TIMEOUT_MS;
RS_U32  gDefaultActionSvc = RS_ACTION_ALLOW;

WCHAR gDataDir[MAX_PATH]   = L"";
WCHAR gLogsDir[MAX_PATH]   = L"";
WCHAR gRulesPath[MAX_PATH] = L"";

static SERVICE_STATUS_HANDLE gStatusHandle = NULL;
static int                   gConsoleMode  = 0;

/* 前向声明：SvcRunBody 在 SERVICE_RUNNING 上报处先用到（C 无隐式声明，
 * MSVC 对「先隐式后 static 定义」直接 C2371 报错） */
static void SvcReportStatus(DWORD state, DWORD win32ExitCode);

/* ------------------------------------------------------------------ */
/* 数据目录拼接：%ProgramData%\RingSeal、其 logs 子目录、rules.tsv 全路径。 */
/* 目录不存在则创建（已存在不算错）。失败返回 0——数据目录是规则持久化      */
/* 与日志落盘的根，拼不出则服务无意义。                                   */
/* ------------------------------------------------------------------ */
static int
SvcPathsInit(void)
{
    DWORD n;

    n = GetEnvironmentVariableW(L"ProgramData", gDataDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH - 16) {
        return 0;
    }
    if (wcscat_s(gDataDir, MAX_PATH, L"\\RingSeal") != 0) {
        return 0;
    }
    if (!CreateDirectoryW(gDataDir, NULL)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            return 0;
        }
    }

    if (wcscpy_s(gLogsDir, MAX_PATH, gDataDir) != 0 ||
        wcscat_s(gLogsDir, MAX_PATH, L"\\logs") != 0) {
        return 0;
    }
    if (!CreateDirectoryW(gLogsDir, NULL)) {
        if (GetLastError() != ERROR_ALREADY_EXISTS) {
            return 0;
        }
    }

    if (wcscpy_s(gRulesPath, MAX_PATH, gDataDir) != 0 ||
        wcscat_s(gRulesPath, MAX_PATH, L"\\rules.tsv") != 0) {
        return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* 注册表参数：HKLM\SYSTEM\CurrentControlSet\Services\RingSealSvc\        */
/* Parameters 下 AskTimeoutMs / DefaultAction——驱动同款风格（键缺失用      */
/* 缺省，不算错误；域外值钳回缺省）。                                     */
/* ------------------------------------------------------------------ */
static void
SvcReadRegistryParams(void)
{
    HKEY  hk = NULL;
    DWORD type;
    DWORD value;
    DWORD size;

    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                      L"SYSTEM\\CurrentControlSet\\Services\\RingSealSvc\\Parameters",
                      0, KEY_READ, &hk) != ERROR_SUCCESS) {
        return; /* 键缺失按缺省运行 */
    }

    size = sizeof(value);
    if (RegQueryValueExW(hk, L"AskTimeoutMs", NULL, &type,
                         (LPBYTE)&value, &size) == ERROR_SUCCESS &&
        type == REG_DWORD && value != 0) {
        gAskTimeoutMsSvc = value;
    }

    size = sizeof(value);
    if (RegQueryValueExW(hk, L"DefaultAction", NULL, &type,
                         (LPBYTE)&value, &size) == ERROR_SUCCESS &&
        type == REG_DWORD &&
        (value == RS_ACTION_ALLOW || value == RS_ACTION_BLOCK)) {
        gDefaultActionSvc = value;
    }

    RegCloseKey(hk);
}

/* ------------------------------------------------------------------ */
/* 运行体：启动序与逆序收尾。返回 0 成功；任一步失败按逆序清掉已完成的     */
/* 步再返回错误码（半初始化服务不停在半开状态——与服务侧错误分支清理        */
/* 约定一致）。                                                          */
/* 日志面最先起最后收：规则加载/驱动连接等早期事件都要能落盘（日志          */
/* 拉取线程在驱动未连时拉取失败静默等下周期，不构成依赖环）。               */
/* ------------------------------------------------------------------ */
static DWORD
SvcRunBody(void)
{
    int rulesOk  = 0;
    int popupOk  = 0;
    int clipOk   = 0;
    int driverOk = 0;
    int pipeOk   = 0;

    if (!SvcPathsInit()) {
        if (gConsoleMode) {
            printf("RingSealSvc: data dir init failed (%lu)\n", GetLastError());
        }
        return ERROR_PATH_NOT_FOUND;
    }
    SvcReadRegistryParams();

    if (!SvcLogStart()) {
        return ERROR_NOT_ENOUGH_MEMORY;
    }
    rulesOk = SvcRulesInit();
    popupOk = SvcPopupInit();
    clipOk  = SvcClipStart();
    if (rulesOk && popupOk && clipOk) {
        driverOk = SvcDriverStart();
        pipeOk   = SvcUiPipeStart();
    }

    if (!rulesOk || !popupOk || !clipOk || !driverOk || !pipeOk) {
        /* 有模块没起来：全量逆序收尾（Stop/Uninit 系列对未启动
         * 状态幂等安全；次序与正常收尾同——发送面用户先于驱动散、
         * 事件递入面先于剪贴板看护散） */
        SvcUiPipeStop();
        SvcLogStopPull();
        SvcDriverStop();
        SvcPopupUninit();
        SvcClipStop();
        SvcRulesUninit();
        SvcLogStop();
        return ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
    }

    SvcLogEvent("svc service started (version %s, console=%d)",
                RS_SVC_VERSION, gConsoleMode);
    SvcReportStatus(SERVICE_RUNNING, ERROR_SUCCESS);
    if (gConsoleMode) {
        printf("RingSealSvc %s running (console mode, Ctrl-C to stop)\n",
               RS_SVC_VERSION);
    }

    WaitForSingleObject(gStopEvent, INFINITE);

    SvcLogEvent("svc service stopping");

    /* 逆序：先停 UI 监听（不再派新连接线程——连接线程是规则变更与
     * 统计查询的入口），再停日志拉取线程（它是驱动口发送面的用户），
     * 再停驱动管理（收 ask 线程收口、关口、销发送面锁）——三口面
     * 用户尽数散去后驱动模块才收，无锁后用以涉已销锁。弹框管道随后
     * （Uninit join 读取线程——SvcClip 事件递入面的唯一写入者先散），
     * 再停剪贴板看护（看护线程退出路径清标记还剪贴板白纸），规则随后，
     * 日志文件最后关（收尾路径上的事件仍尽量落盘——拉取线程已停但
     * 文件面写到 SvcLogStop 前一直开着）。 */
    SvcUiPipeStop();
    SvcLogStopPull();
    SvcDriverStop();
    SvcPopupUninit();
    SvcClipStop();
    SvcRulesUninit();
    SvcLogStop();
    return ERROR_SUCCESS;
}

/* ------------------------------------------------------------------ */
/* SCM 面                                                                */
/* ------------------------------------------------------------------ */
static void
SvcReportStatus(DWORD state, DWORD win32ExitCode)
{
    SERVICE_STATUS ss;

    if (gStatusHandle == NULL) {
        return; /* 控制台直跑形态无 SCM 句柄 */
    }
    memset(&ss, 0, sizeof(ss));
    ss.dwServiceType             = SERVICE_WIN32_OWN_PROCESS;
    ss.dwCurrentState            = state;
    ss.dwWin32ExitCode           = win32ExitCode;
    ss.dwControlsAccepted        = (state == SERVICE_START_PENDING)
                                   ? 0 : SERVICE_ACCEPT_STOP;
    ss.dwCheckPoint              = 0;
    ss.dwWaitHint                = 0;
    SetServiceStatus(gStatusHandle, &ss);
}

static DWORD WINAPI
SvcCtrlHandler(DWORD control, DWORD eventType, LPVOID eventData, LPVOID context)
{
    (void)eventType;
    (void)eventData;
    (void)context;

    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        SvcReportStatus(SERVICE_STOP_PENDING, ERROR_SUCCESS);
        SetEvent(gStopEvent); /* stop 置事件（issue 明定形态） */
        return ERROR_SUCCESS;
    case SERVICE_CONTROL_INTERROGATE:
        return ERROR_SUCCESS;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

static void WINAPI
SvcServiceMain(DWORD argc, LPWSTR *argv)
{
    DWORD rc;

    (void)argc;
    (void)argv;

    gStatusHandle = RegisterServiceCtrlHandlerExW(
        L"RingSealSvc", SvcCtrlHandler, NULL);
    if (gStatusHandle == NULL) {
        return;
    }

    SvcReportStatus(SERVICE_START_PENDING, ERROR_SUCCESS);
    rc = SvcRunBody();
    SvcReportStatus(SERVICE_STOPPED, rc);
}

/* 控制台直跑形态：Ctrl-C/Ctrl-Break 置同一停止事件，与服务停止同路径 */
static BOOL WINAPI
SvcConsoleCtrlHandler(DWORD ctrlType)
{
    switch (ctrlType) {
    case CTRL_C_EVENT:
    case CTRL_BREAK_EVENT:
    case CTRL_CLOSE_EVENT:
        SetEvent(gStopEvent);
        return TRUE;
    default:
        return FALSE;
    }
}

/* ------------------------------------------------------------------ */
/* install / uninstall 动词                                              */
/* ------------------------------------------------------------------ */
static int
SvcInstall(void)
{
    SC_HANDLE scm     = NULL;
    SC_HANDLE svc     = NULL;
    WCHAR     path[MAX_PATH];
    int       rc      = 1;

    if (GetModuleFileNameW(NULL, path, MAX_PATH) == 0) {
        printf("install: GetModuleFileName failed (%lu)\n", GetLastError());
        return 1;
    }

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CREATE_SERVICE);
    if (scm == NULL) {
        printf("install: OpenSCManager failed (%lu)\n", GetLastError());
        return 1;
    }

    /* DEMAND_START 缺省（issue 明定）：管控面服务的启动节奏由部署方
     * 与驱动安装面共同决定，v1 不自动抬成 AUTO。服务二进制路径即
     * 本 exe 全路径；run 动词由 SCM 语义自带（服务进程入口即跑服务）。 */
    svc = CreateServiceW(scm,
                         L"RingSealSvc",
                         L"RingSeal Service",
                         SERVICE_ALL_ACCESS,
                         SERVICE_WIN32_OWN_PROCESS,
                         SERVICE_DEMAND_START,
                         SERVICE_ERROR_NORMAL,
                         path,
                         NULL, NULL, NULL, NULL, NULL);
    if (svc == NULL) {
        printf("install: CreateService failed (%lu)\n", GetLastError());
    } else {
        printf("install: service '%s' created (demand start)\n", RS_SVC_NAME);
        CloseServiceHandle(svc);
        rc = 0;
    }

    CloseServiceHandle(scm);
    return rc;
}

static int
SvcUninstall(void)
{
    SC_HANDLE scm = NULL;
    SC_HANDLE svc = NULL;
    int       rc  = 1;

    scm = OpenSCManagerW(NULL, NULL, SC_MANAGER_CONNECT);
    if (scm == NULL) {
        printf("uninstall: OpenSCManager failed (%lu)\n", GetLastError());
        return 1;
    }

    svc = OpenServiceW(scm, L"RingSealSvc", DELETE);
    if (svc == NULL) {
        printf("uninstall: OpenService failed (%lu)\n", GetLastError());
    } else {
        if (DeleteService(svc)) {
            printf("uninstall: service '%s' deleted\n", RS_SVC_NAME);
            rc = 0;
        } else {
            printf("uninstall: DeleteService failed (%lu)\n", GetLastError());
        }
        CloseServiceHandle(svc);
    }

    CloseServiceHandle(scm);
    return rc;
}

/* ------------------------------------------------------------------ */
/* main：动词解析（产品无 CLI——用法面只覆盖安装与调试入口）。               */
/* 入口形态三选一：                                                       */
/*   - 无参数：SCM 服务入口——StartServiceCtrlDispatcher 是首步也是           */
/*     唯一步（SCM 拉起服务进程不给任何参数；直接双击无 SCM 时              */
/*     分派失败、提示走 run -console）；                                  */
/*   - install / uninstall：装/摘服务即返回；                             */
/*   - run [-console]：控制台直跑形态便于调试（-console 是明示要求；         */
/*     无控制台的 run 等价——两形都跳过 SCM 直接跑运行体）。                */
/* ------------------------------------------------------------------ */
int main(int argc, char **argv)
{
    int i;
    int runVerb = 0;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "install") == 0) {
            return SvcInstall();
        }
        if (strcmp(argv[i], "uninstall") == 0) {
            return SvcUninstall();
        }
        if (strcmp(argv[i], "run") == 0 || strcmp(argv[i], "-console") == 0) {
            runVerb = 1;
        }
    }

    gStopEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (gStopEvent == NULL) {
        printf("RingSealSvc: CreateEvent failed (%lu)\n", GetLastError());
        return 1;
    }

    if (runVerb) {
        /* 控制台直跑形态（issue 明定便于调试）：跳过 SCM 分派，
         * 主线程直接跑运行体 */
        DWORD rc;

        gConsoleMode = 1;
        SetConsoleCtrlHandler(SvcConsoleCtrlHandler, TRUE);
        rc = SvcRunBody();
        CloseHandle(gStopEvent);
        gStopEvent = NULL;
        return rc == ERROR_SUCCESS ? 0 : 1;
    }

    /* SCM 形态：StartServiceCtrlDispatcher 把主线程交给 SCM，
     * ServiceMain 在新线程里跑运行体。直接双击（无 SCM）时
     * 分派失败 ERROR_FAILED_SERVICE_CONTROLLER_CONNECT——提示走
     * -console 形态，不算崩溃。 */
    {
        SERVICE_TABLE_ENTRYW table[2];
        DWORD err;

        memset(table, 0, sizeof(table));
        table[0].lpServiceName = (LPWSTR)L"RingSealSvc";
        table[0].lpServiceProc = SvcServiceMain;

        if (!StartServiceCtrlDispatcherW(table)) {
            err = GetLastError();
            CloseHandle(gStopEvent);
            gStopEvent = NULL;
            if (err == ERROR_FAILED_SERVICE_CONTROLLER_CONNECT) {
                printf("RingSealSvc %s\n"
                       "not started by SCM — use 'run -console' for debugging\n"
                       "usage: RingSealSvc.exe install | uninstall | run [-console]\n",
                       RS_SVC_VERSION);
            } else {
                printf("RingSealSvc: StartServiceCtrlDispatcher failed (%lu)\n", err);
            }
            return 1;
        }
    }

    CloseHandle(gStopEvent);
    gStopEvent = NULL;
    return 0;
}
