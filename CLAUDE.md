# CLAUDE.md

给本仓库所有 coding agent 的说明，由 ./dev.sh init-repo 生成后按本项目裁剪
（人维护，流水线里已保护，agent 不能改）。写清楚的地方 agent 不用猜，
写错的地方 agent 会一直错下去。

## 项目结构

Windows 内核级权限管控工具（RingSeal）。**语言分栈（所有者 2026-12-21 裁定）**：
内核与契约层是 C，UI 层是 C++ + Dear ImGui。

- `driver/` — 内核驱动 **RingSeal.sys**（C）：minifilter（文件读写管控）+ WFP
  callout（联网管控）。内核决策点：规则匹配 → 无规则则问用户态服务。
- `service/` — 用户态服务 **RingSealSvc.exe**（C，SCM）：连驱动通信口、
  分发弹框、规则持久化与向内核同步、剪贴板管控、写日志、对 UI 的管道服务。
- `popup/` — 弹框程序 **RingSealPop.exe**（C++/Dear ImGui，服务按需拉起）：
  一次待决访问给出六种选择（放行本次/禁止本次/放行此软件全部/禁止此软件
  全部/仅允许此目标/永久禁止此目标），选择回执给服务。
- `gui/` — 主界面 **RingSealGui.exe**（C++/Dear ImGui）：规则增删查、日志与
  文件夹访问查看、状态统计、剪贴板开关——产品是带界面的软件，无 CLI。
- `ui-base/` — **UI 基座**（C++）：Dear ImGui 的 DX11 壳、字体与图标加载、
  Parsec 级风格基线 `RsTheme`——popup 与 gui 共用（风格常量只此一份）。
- `common/` — **跨内核/用户态的契约层**（C）：`RsProto.h`（消息结构，两态
  共用，内核侧先定义 `RS_KERNEL` 再包含；头文件带 `extern "C"` 守卫，C++
  组件直接复用）+ 便携核心（`RsRules.*` 规则模型与匹配、`RsLog.*` 日志）。
- `third_party/imgui/`、`third_party/freetype/` — vendored 第三方源（见「依赖」）。
- `tests/` — 便携核心的单元测试（gcc；`make -C tests`）。
- `.github/workflows/ci.yml` — 全部编译验证（受保护，人改；见下节）。

## 怎么编译和测试

编译验证面有两道：**容器快速反馈**（派生镜像）+ **GitHub CI**（验收权威）。

agent 与 verify 容器跑派生镜像（`.orchestrator/agent.Dockerfile`：gcc/make + mingw-w64）：

| 改了什么 | 容器里的自查命令 | 语义 |
|---|---|---|
| `common/`、`tests/` | `make -C tests` | verify 硬门（与 CI 的 ubuntu-tests 同一命令） |
| `service/` | `x86_64-w64-mingw32-gcc -fsyntax-only -std=c11 -Icommon -Wall <file>` | 快速语法自查；fltuser.h 等 WDK 头 mingw 没有，缺头文件记一句跳过即可 |
| `popup/`、`gui/`、`ui-base/`（C++） | `x86_64-w64-mingw32-g++ -fsyntax-only -std=c++17 -Icommon -Ithird_party/imgui <file>` | 快速语法自查，非权威 |
| `driver/` | 无——WDK 只存在于 Windows，容器编不了 | 只能等 GitHub CI |

GitHub CI（`.github/workflows/ci.yml`，验收权威）：

| job | 内容 |
|---|---|
| `ubuntu-tests` | `make -C tests`（gcc：便携核心测试） |
| `windows-driver` | MSBuild `driver/RingSeal.vcxproj`（windows-2022 runner，WDK 工具集，x64 Release） |
| `windows-user` | MSBuild `service/`、`popup/`、`gui/`、`ui-base/` 各 vcxproj（v143，x64 Release） |

改工程文件（vcxproj/Makefile）与改 C 源文件同权重：工程文件坏了，CI 就是编不过。
`.github/` 受保护——CI 工作流的改动由人做，issue 里要求 agent 改 CI 是无效条款。

**WDK 真头镜像（driver/ 任务的硬纪律）**：`/work/refs/wdk/` 落地了 ralish/win-headers
钉住的 **10.0.26100** 树（与 CI runner 的 WDK 版本一致，只读、不进提交）：`km/`
（fwpsk.h / fwpmk.h / ndis.h / fltKernel.h / ntddk.h …）与 `shared/`（fwpstypes.h /
fwptypes.h / ntddndis.h …）。**任何 WDK 头世界的事实——结构成员名、宏守卫、
原型签名、类型嵌套——先读真头核实，不要从 CI 日志尾巴反推**（实证教训：四轮
CI 分别烧在 NDIS6 宏守卫、结构成员差一层、库文件不存在——全是真头里一读
就有答案的事实）。注意两点：MSDN 各 API 页的「Library:」行对内核任务常指
用户态宿主库，内核工程以官方样例的 vcxproj 链接表为准；该镜像只有头文件，
没有 import 库（.lib）——链接面问题仍只能 CI 验证。

## 代码生成

无。

## 依赖

标准库优先。本仓能力面（minifilter 的 fltmgr、网络的 WFP/Fwpsp、用户态的
Win32 API）都是 Windows 系统自带。**UI 层例外（所有者 2026-12-21 裁定，
在此登记）**：

- **Dear ImGui**（ocornut 官方仓，vendored 进 `third_party/imgui/`，固定
  release tag；升级需单独立项）——UI 层的全部界面渲染。
- **FreeType**（官方仓，vendored 进 `third_party/freetype/`）——
  `IMGUI_ENABLE_FREETYPE` 高质量字体光栅化。
- **FontAwesome Free 图标字体**（CC BY 4.0）——合并进 ImGui 主字体；
  署名放关于页与 README。

字体主链走**运行时系统字体**（雅黑首位、Segoe UI 作纯英文系统降级位——
2026-12-25 裁定，见「约定」风格基线第 1 条），仓内不分发字体资产；如改仓内分发
（Inter / 思源黑体，SIL OFL）须在收尾登记。
vendored 目录的 license 文件照搬进仓，不许删。

其余一切依赖仍照旧：真遇到非引不可的，issue 立项说明，收尾点名依赖、版本、
为什么、放弃的备选；停人工合并位。

## 约定

- `driver/`、`service/`、`common/`：**C11**；`popup/`、`gui/`、`ui-base/`：
  **C++17**（.cpp 源文件）。文件内空格缩进（4），编码 UTF-8，MSVC 工程
  带 `/utf-8` 编译选项。
- **内核态（driver/）铁律**：禁 CRT（内存 `RtlCopyMemory`/`RtlZeroMemory`、
  字符串 `RtlStringCch*`、分配 `ExAllocatePool2` 非分页 + 池标签 `RS_TAG`）、
  禁浮点；DISPATCH_LEVEL 可达路径禁可分页内存与等待；每条错误分支必须有
  清理（释放/解注册），泄漏即蓝屏级缺陷。
- 用户态组件只用 Win32 API + Dear ImGui（不引 CLR/WPF/Qt）；句柄与内存
  每条错误分支都要有清理（C++ 侧 RAII 可用则用）；常驻线程必须有明确退出路径。
- **UI 风格基线（所有者 2026-12-21 裁定，参照 Parsec 客户端的现代质感）**，
  落在 `ui-base/RsTheme.h`，popup 与 gui 一体适用：
  1. **禁默认 ProggyClean 点阵字体**——运行时加载系统无衬线字体链：**雅黑
     （msyh）首位、Segoe UI 作纯英文系统降级位**（2026-12-25 裁定：imgui
     字体合并按首字型命中，雅黑首则 ASCII 同走雅黑、整体字形统一；
     glyph ranges 含中文常用集），imgui_freetype 抗锯齿必开；图标经
     FontAwesome 合并进主字体；
  2. **间距与圆角**——WindowPadding/FramePadding/ItemSpacing 较 ImGui 默认
     放大 30%–50%；按钮/卡片圆角 4–8px；配色低饱和暗色（#18181B / #1E1E2E
     底 + 柔和强调色），**禁用默认亮蓝高亮**；
  3. **微装饰与动效**——卡片边框/渐变/自定义控件经 ImDrawList 绘制；悬停、
     页面切换等状态过渡用 DeltaTime 插值，不做生硬跳变。
- **common/ 是契约层**：`RsProto.h` 的结构字段只加不改不删；`RsRules` 的
  匹配语义（精确/前缀/通配、忽略大小写、首条命中、次序优先）变更时，
  driver/ 的内核等价实现必须同一改动同步，tests/ 先红后绿。
- 内核侧模块前缀 `K`（KRules/KLog/KComm/KProcess），用户态前缀 `Rs`。

## 文档

本仓当前无用户文档层（阶段目标＝可编译的 v1 骨架，无「怎么用」的读者）。
只维护本 CLAUDE.md 与 issue 正文；产品成型后按编排器文档标准再建 `docs/`
用户层（届时此节同步改）。
