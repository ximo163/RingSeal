/*
 * RsSvc.h — RingSealSvc.exe 内部声明中心（用户态服务，C11）。
 *
 * 模块划分（issue #5 + issue #6 扩）：
 *   SvcMain.c   — SCM 骨架：install/uninstall/run 动词 + ServiceMain/Handler；
 *   SvcDriver.c — 驱动通信口管理：连接/重连、FilterGetMessage 收 ask、
 *                 FilterReplyMessage 回执、FilterSendMessage 发送面共享；
 *   SvcPopup.c  — 弹框进程与 \\.\pipe\RingSealPopup 管道：按需拉起、
 *                 REGISTER/ASK/DECISION 分发 + 读取线程收 CLIP_EVENT
 *                 （issue #6 重构：帧到达不再限分发窗口内）；
 *   SvcRules.c  — 规则表（服务侧带 serial）+ rules.tsv 持久化 + 内核全量同步；
 *   SvcLog.c    — 内核日志拉取落盘 + 服务自身事件 + 内存环（UI 管道 LOG_PULL）；
 *   SvcUiPipe.c — \\.\pipe\RingSealUi 行协议服务端（主界面对接面）；
 *   SvcClip.c   — 剪贴板管控（issue #6）：接管开关 + config.tsv 持久化 +
 *                 内建剪贴板环 + 遮蔽看护 + Ctrl+V 放行窗 + 写入者日志。
 *
 * 线程模型（issue #5）：收 ask（驱动管理线程）、拉日志、UI 管道监听各一个
 * 线程；UI 每次连接再派一个连接线程（一次一个连接，同时至多一个在跑）；
 * 弹框管道无线程——分发全程在驱动管理线程内同步完成（弹框本就是串行 UI）。
 * 一切线程以 gStopEvent 为退出信号，main join 全部线程再收尾。
 *
 * 约定：用户态组件只用 Win32 API；句柄与内存每条错误分支都要有清理；
 * 宽串域为 Windows WCHAR（RS_WCHAR 恒 16 位，与 WCHAR 同宽——静态断言在
 * SvcMain.c 落地，两型互转直接强转）。
 */

#ifndef RS_SVC_H
#define RS_SVC_H

#include <windows.h>

#include "RsProto.h"
#include "RsRules.h"
#include "RsLog.h"

#define RS_SVC_VERSION   "0.2.0"
#define RS_SVC_NAME      "RingSealSvc"
#define RS_SVC_EXE_NAME  "RingSealSvc.exe"

/* 数据目录与文件布局（%ProgramData%\RingSeal\ 下；宽串字面量在 SvcMain.c
 * 拼出——用户态 .c 里 L"" 宽字面量是原生 16 位，契约层窄串限制不约束
 * 模块内部常量） */

/* 服务侧内存环容量（内核日志条目；UI 管道 LOG_PULL 的数据源） */
#define RS_SVC_LOGRING_CAP 2048u

/* UI 管道一次 LOG_PULL 的应答上限（行） */
#define RS_UI_LOGPULL_MAX 256u

/* ------------------------------------------------------------------ */
/* 全局停止事件（SvcMain 持有；服务停止/控制台 Ctrl-C 时置位）            */
/* ------------------------------------------------------------------ */
extern HANDLE gStopEvent;

/* 服务运行期参数（SvcMain 启动时从驱动同款注册表 Parameters 读出；
 * 键缺失用缺省，不算错误——与驱动侧取舍一致）：
 *   gAskTimeoutMsSvc  — 弹框回执等待毫秒数，缺省 RS_POPUP_WAIT_TIMEOUT_MS
 *                       （与驱动 AskTimeoutMs 同义同源，契约见 RsProto.h）；
 *   gDefaultActionSvc — 弹框超时/失败时服务回内核的缺省方向，缺省 allow。 */
extern ULONG  gAskTimeoutMsSvc;
extern RS_U32 gDefaultActionSvc;

/* 数据目录全路径（宽串，启动时拼好只读）：…\RingSeal 与 …\RingSeal\logs */
extern WCHAR gDataDir[MAX_PATH];
extern WCHAR gLogsDir[MAX_PATH];
extern WCHAR gRulesPath[MAX_PATH];

/* ------------------------------------------------------------------ */
/* SvcDriver — 驱动通信口                                               */
/*                                                                      */
/* 驱动管理线程独占口的收/回面（FilterGetMessage/FilterReplyMessage）；   */
/* 发送面（FilterSendMessage：LOG_PULL/RULES 系/STATS）经 SvcDriverSend   */
/* 共享——内部临界区把「用口」与「关口」串行化，关闭不发生在发送半途。     */
/* ------------------------------------------------------------------ */

/* 连接口 + 拉起驱动管理线程；失败返回 0（线程未起/口未连不算致命——
 * 管理线程内含重连循环，只有线程创建失败才报 0）。 */
int  SvcDriverStart(void);

/* 置退出势：唤醒管理线程收 loop（stop 事件由 main 统一置，本函数只做
 * 模块内收尾同步）并 join；口句柄在此关闭。幂等。 */
void SvcDriverStop(void);

/* 共享发送面：向内核发 input（首 RS_U32 为消息类型）并收应答。
 * 未连接/发送失败返回 0；成功返回 1（bytesReturned 可空）。
 * 可重入：内部临界区串行化；调用线程不限（日志拉取线程/规则同步/
 * UI 管道连接线程都经此进内核）。 */
int  SvcDriverSend(const void *input, DWORD inLen,
                   void *output, DWORD outLen, DWORD *bytesReturned);

/* 当前是否已连上驱动（供 UI status 应答与日志事件） */
int  SvcDriverConnected(void);

/* ------------------------------------------------------------------ */
/* SvcPopup — 弹框进程与弹框管道                                        */
/*                                                                      */
/* 线程模型（issue #6 重构）：读取线程一条——帧到达不再限分发窗口内          */
/* （CLIP_EVENT 在弹框常驻期任意时刻到来：Ctrl+V/变更监视是常驻事件面，     */
/* 服务只在分发窗口内读管会丢事件、更会因帧流错位把事件帧当 DECISION        */
/* 消费——两路都是病态）。首 ask 到达时若 popup 未连上则拉起进程并等它连管   */
/* 注册（v1 用普通 CreateProcess——服务跑 SYSTEM 而交互用户在会话 1，       */
/* 拉起的弹框落在会话 0 不可见；CreateProcessAsUser 形留待真机调，限制在    */
/* 此成文）；DECISION 帧按 serial 投递到分发等待位，CLIP_EVENT 帧即收即     */
/* 转 SvcClipReportEvent。读写失败/超时即弃管，下个 ask 重新拉起（「断开    */
/* 后有新 ask 再拉起」）。接管开关变更经 SvcPopupNotifyClipMode 推送       */
/* CLIP_MODE 帧（写面失败弃管——弹框常驻开关事实源以此为准）。              */
/* ------------------------------------------------------------------ */

/* 初始化弹框模块（创建管实例所需状态，不建管不拉进程）；失败返回 0。 */
int  SvcPopupInit(void);

/* 收尾：关管句柄 + join 读取线程（不杀弹框进程——服务停止时弹框进程
 * 读管失败自退）。 */
void SvcPopupUninit(void);

/* 分发一次待决：向弹框写 RS_POP_ASK 并在 timeoutMs 内等同 serial 的
 * RS_POP_DECISION 投递。成功返回 decision（RS_DEC_* 六选一）；超时/
 * 失败/进程异常返回 0——调用方按缺省方向折成 *_ONCE 回内核。serial
 * 透传自内核询问。 */
RS_U32 SvcPopupDispatch(const RS_KERNEL_ASK *ask, ULONG timeoutMs);

/* 推送剪贴板接管开关到弹框（CLIP_MODE 帧）：未连接不动作（弹框上线
 * 注册时由服务补推当前值——REGISTER 处理路径成文）。返回是否写出。 */
int  SvcPopupNotifyClipMode(RS_U32 mode);

/* ------------------------------------------------------------------ */
/* SvcClip — 剪贴板管控（issue #6）                                      */
/*                                                                      */
/* 平台边界（issue 原文诚实口径）：Windows 公共 API 枚举不了「谁在读取」    */
/* 剪贴板——v1 记录全部写入者（popup 变更监视 + GetClipboardOwner 进程）；  */
/* 读取者因平台无公共观测面不追踪，但接管开启后外部读到的是标记而非真实     */
/* 内容，安全目的已达成。会话 0 限制：钩子/监听住在 popup 常驻，服务只在    */
/* 会话 0 做剪贴板写入与开关管理。                                        */
/*                                                                      */
/* 线程模型：看护线程一条（~500ms 节拍）——遮蔽写/放行发布/收口重遮全在      */
/* 这一处（单写者无竞争）；事件递入（SvcClipReportEvent）只翻标志抄小       */
/* 缓冲。开关控制面（SvcClipSetMode）只翻原子 + 写 config.tsv + 日志，     */
/* 遮蔽/清标记由看护线程下一拍边沿完成——控制面零阻塞。                     */
/* ------------------------------------------------------------------ */

/* 注册私有格式 + 加载 config.tsv 开关 + 拉起看护线程。失败返回 0。 */
int  SvcClipStart(void);

/* 停看护线程（退出路径内清标记——服务散了不留遮蔽挡用户）。幂等。
 * 调用时序约束：弹框管道（SvcPopupUninit join 读取线程——本模块
 * 事件递入面的唯一写入者）必须先散，否则递入面撞上已销临界区。 */
void SvcClipStop(void);

/* 接管开关（UI 管道 CLIP on|off 的落点）：翻原子 + 持久化 config.tsv +
 * 日志；恒返回 1（失败面只有 config 写败——日志如实记，开关本身仍翻）。 */
int  SvcClipSetMode(int on);

/* 当前开关状态（CLIP status / STATUS 应答面）：1=接管开 0=关。 */
int  SvcClipStatus(void);

/* 剪贴板事件递入（SvcPopup 读取线程 → 本模块）：按「最近一次」合并
 * 进事件槽，看护线程拍面消费。frame 契约见 RsProto.h CLIP_EVENT 段。 */
void SvcClipReportEvent(const RS_POP_MESSAGE *frame);

/* UI 管道拉取面（issue #40，CLIP_LOG / CLIP_VIEW 词条服务端）：
 * 两份快照结构 + 两份拉取函数。行文本化（UTF-8 转换/TAB 拼接）在
 * SvcUiPipe 侧——本面只出二进制字段，格式化在锁外。 */

/* 访问记录行：time（Unix epoch 秒，服务侧墙钟化后与 LOG 词条同口径）+
 * isCtrlV（0=writer 写入者 / 1=ctrlv 用户按键放行粘贴）+ pid +
 * process（映像全路径，不可考清零串）。 */
typedef struct RS_CLIP_LOG_ROW {
    RS_U64   timeEpochSec;
    RS_U32   pid;
    RS_U32   isCtrlV;
    RS_WCHAR process[RS_PROCESS_MAX];
} RS_CLIP_LOG_ROW;

/* 内建剪贴板槽位行：idx（环内序位，0 最老）+ time（入环时刻，Unix
 * epoch 秒）+ pid + writer（写入者映像，不可考清零串）。文本本体
 * 不上桌——契约明定内容不出服务进程边界。 */
typedef struct RS_CLIP_VIEW_ROW {
    RS_U32   idx;
    RS_U64   timeEpochSec;
    RS_U32   pid;
    RS_WCHAR writer[RS_PROCESS_MAX];
} RS_CLIP_VIEW_ROW;

/* 内建剪贴板环容量上限（SvcClip.c 的 RS_CLIP_RING_CAP 同值——拉取侧
 * 定容快照缓冲的成文口径；SvcClip.c 内有静态断言核对两值一致） */
#define RS_CLIP_VIEW_MAX 8u

/* 访问记录快照（CLIP_LOG 数据源）：环内现存条目按时间升序抄进 out，
 * 返回条数（至多 maxCount）。环空/未初始化返回 0——如实空态。 */
RS_U32 SvcClipLogPull(RS_CLIP_LOG_ROW *out, RS_U32 maxCount);

/* 内建剪贴板槽位快照（CLIP_VIEW 数据源）：环内现存条目按序位
 * （0 最老）抄进 out，返回条数（至多 maxCount——上限 RS_CLIP_VIEW_MAX）。 */
RS_U32 SvcClipViewPull(RS_CLIP_VIEW_ROW *out, RS_U32 maxCount);

/* ------------------------------------------------------------------ */
/* SvcRules — 规则表 + 持久化 + 内核同步                                 */
/*                                                                      */
/* 服务侧规则序号（serial）语义（v1 成文）：rules.tsv 行格式不含 serial    */
/* （common 的 TAB 五段式），serial 由服务在加载时按文件行序从 1 编起、    */
/* 新增时单调递增分配；服务重启后序号重编——serial 是服务寿命内的稳定       */
/* 标识（UI 增删与内核走线的对照键），不是跨重启的持久主键。              */
/*                                                                      */
/* 变更即同步：增/删/清/弹框落规则 → 重写 rules.tsv + 内核全量同步         */
/* （先 RULES_CLEAR 再分批 RULES_SET，批 ≤ RS_WIRE_RULES_MAX——v1 全量      */
/* 同步，简单正确）。未连驱动时跳过同步，连上后的首次同步由驱动管理线程    */
/* 触发（SvcDriver 连接成功后调 SvcRulesSyncToKernel），不丢变更。         */
/* ------------------------------------------------------------------ */

int  SvcRulesInit(void);
void SvcRulesUninit(void);

/* 增规则：入表 + 持久化 + 同步。成功返回 1 且 outSerial（可空）带新序号；
 * 入参非法/表满返回 0。进程/目标串为 RS_WCHAR 宽串（ASCII 域零扩展语义
 * 与 common 一致；服务内直用 WCHAR）。 */
int  SvcRulesAddRule(RS_U32 action, RS_U32 kind,
                     const WCHAR *process, const WCHAR *target, RS_U32 flags,
                     RS_U64 *outSerial);

/* 按 serial 删除；找不到返回 0。成功同样触发持久化 + 同步。 */
int  SvcRulesDeleteBySerial(RS_U64 serial);

/* 清空（UI 管道 RULE_CLEAR）；持久化 + 同步。 */
int  SvcRulesClearAll(void);

/* 弹框六决策落规则（SvcDriver 回执路径调用）：*_ONCE 不落返回 0；
 * *ALL → process 精确 + target "*" + WILDCARD；*TARGET → process/target
 * 双精确（flags=0）——翻译语义与内核 KRuleFromDecision 逐字一致。
 * net 类 *TARGET 走 SvcRulesNetAddTarget 解析展开面（issue #39）。 */
int  SvcRulesLandDecision(RS_U32 decision, RS_U32 kind,
                          const WCHAR *process, const WCHAR *target);

/* net 类规则入库面（issue #39）：目标为域名形时 GetAddrInfoW 解析、
 * 每个 A/AAAA 结果落一条等价 ip:port 规则（多地址全展开，口照原词；
 * 无口/口 0 按纯 IP 任意端口契约形展开）；IP 字面量形直落入表。
 * 解析失败/畸形目标返回 0——调用方如实报错，不落静默空规则。
 * file 类规则仍走 SvcRulesAddRule 直入（本面只管 net 目标）。 */
int  SvcRulesNetAddTarget(RS_U32 action, const WCHAR *process,
                          const WCHAR *target, RS_U32 flags);

/* 内核全量同步：CLEAR + 分批 SET。未连接返回 0 不算错误（连接成功时
 * 会补一次全量）；连接下失败返回 0（调用方记日志）。 */
int  SvcRulesSyncToKernel(void);

/* 快照拷贝（UI 管道 RULE_LIST 用）：把表内规则按次序抄进 out 数组
 * （serials 平行数组同序），返回条数；out 为 NULL 时只返回条数。 */
RS_U32 SvcRulesSnapshot(RS_RULE *out, RS_U64 *serials, RS_U32 maxCount);

/* 当前规则条数（UI status 用） */
RS_U32 SvcRulesCount(void);

/* ------------------------------------------------------------------ */
/* SvcLog — 日志落盘 + 内存环                                            */
/*                                                                      */
/* 两个落点：                                                            */
/*   1. 文件：%ProgramData%\RingSeal\logs\<YYYY-MM-DD>.log 追加写          */
/*      （经 common/RsLog——一行一条，RsLog 自带时间戳前缀）；跨零点按      */
/*      日换文件重开。内核条目行格式：                                   */
/*        k<TAB>serial<TAB>kind<TAB>op<TAB>action<TAB>pid<TAB>进程<TAB>目标 */
/*      服务自身事件行前缀「svc」（kind 位以文本前缀区分两类行——issue      */
/*      原文语义：服务事件与内核条目写同一日志，靠行首词区分）。           */
/*   2. 内存环：内核条目原样（RS_KERNEL_LOG 二进制语义）入环，容量           */
/*      RS_SVC_LOGRING_CAP——UI 管道 LOG_PULL 的数据源；服务事件不进环      */
/*      （行协议字段序同 RS_KERNEL_LOG，事件行无对应槽位）。               */
/* 拉到的 RS_KERNEL_LOG 直接格式化/入环，不在协议与日志间做二次转换。      */
/* ------------------------------------------------------------------ */

/* 打开当日日志文件 + 拉起周期拉取线程（~1s 一批）。失败返回 0。 */
int  SvcLogStart(void);

/* 只停拉取线程（文件面照开）：拉取线程是驱动口发送面的用户，必须先
 * 于 SvcDriverStop 散——收尾次序的中间步。幂等。 */
void SvcLogStopPull(void);

/* 停拉取线程（幂等）+ 关文件。幂等。 */
void SvcLogStop(void);

/* 服务自身事件（启动、驱动连接成败、弹框超时、规则变更……）写当日日志；
 * fmt 为 printf 形（行内不含 \n——RsLog 自带换行）。 */
void SvcLogEvent(const char *fmt, ...);

/* 内存环拉取：返回环内 serial > cursor 的条目（升序，至多 maxCount 条，
 * 抄进 out）。返回条数；环内暂无更多返回 0。 */
RS_U32 SvcLogRingPull(RS_U64 cursor, RS_KERNEL_LOG *out, RS_U32 maxCount);

/* 内核 KeQueryInterruptTime 的 100ns 计数 → Unix epoch 秒（契约注释
 * 细化，issue #10：UI 管道 LOG 行的 time 字段是 Unix epoch 秒——服务
 * 侧换算墙钟后上桌，两端免再换算）。
 * 锚：SvcLogStart 时一次性采样「FileTime 墙钟（UTC 100ns）−
 * KeQueryInterruptTime 对应计数」差值——用户态没有 KeQueryInterruptTime，
 * 用 GetSystemTimeAsFileTime + GetSystemTimePreciseAsFileTime 双采样
 * 夹 QueryInterruptTime 等价量（u64QueryInterruptTime 经
 * 无文档的 KUSER_SHARED_DATA？否——不用它：服务不引无文档面）。
 * 实装：QueryInterruptTime()（Win32 文档面，real-time 同一计数源）。
 * 采样往返误差 ≤ 几十毫秒——日志时间戳语义容差充裕。 */
RS_U64 SvcLogInterruptToEpochSec(RS_U64 interruptTime100ns);
/* 立即重采启动锚（见 SvcLog.c 实现头注——startHidden 伪起跑场景备用，
 * v1 无人调用，只加不改原则下的完整面登记）。 */
void   SvcLogResampleBootAnchor(void);

/* ------------------------------------------------------------------ */
/* SvcUiPipe — \\.\pipe\RingSealUi 行协议服务端                          */
/*                                                                      */
/* 协议契约成文于 common/RsProto.h 尾部（两端一份契约）。一次一个连接：    */
/* 监听线程循环建实例 + 等连接；连接成立即派连接线程伺候，监听线程随即     */
/* 等它结束后才接受下一连接（ overlap 等待期间新客户端 CreateFile 得       */
/* ERROR_PIPE_BUSY——主界面侧重连退避是它的客户端单的事）。                 */
/* ------------------------------------------------------------------ */

int  SvcUiPipeStart(void);
void SvcUiPipeStop(void);

/* ------------------------------------------------------------------ */
/* SvcDns — 域名目标的服务侧解析展开（issue #39）                        */
/*                                                                      */
/* 契约背景：内核联网匹配面只认字面 ip:port（IP-only 契约）——域名形       */
/* 目标必须在本面展开成等价 ip:port 规则后才入表，否则静默永不命中。     */
/* 解析时效取舍：一次性快照（v1 简单形）——解析发生在入库当下，域名后续   */
/* 改指不追随，无后台重解析（成文于 SvcDns.c 头注）。                    */
/* ------------------------------------------------------------------ */

/* 展开回调：逐地址递出格式化好的 ip[:port] 目标串；返回 0 中断展开。 */
typedef int (*SvcDnsTargetCb)(const WCHAR *targetWide, void *ctx);

/* 解析 hostWide（纯域名主机段，已剥口）并逐 A/AAAA 结果回调。
 * port/hasPort 是原词端口事实——口 0 与无口同按纯 IP 任意端口契约形
 * 展开（无端口段）。解析失败/零结果/回调中断返回 0；至少一条递出
 * 返回 1。 */
int  SvcDnsResolveExpand(const WCHAR *hostWide, unsigned int port, int hasPort,
                         SvcDnsTargetCb cb, void *ctx);

#endif /* RS_SVC_H */
