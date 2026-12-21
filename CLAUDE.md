# CLAUDE.md

给本仓库所有 coding agent 的说明，由 ./dev.sh init-repo 生成后按本项目裁剪
（人维护，流水线里已保护，agent 不能改）。写清楚的地方 agent 不用猜，
写错的地方 agent 会一直错下去。

## 项目结构

Windows 内核级权限管控工具（RingSeal，纯 C）。五个组件 + 一个契约层：

- `driver/` — 内核驱动 **RingSeal.sys**：minifilter（文件读写管控）+ WFP
  callout（联网管控）。内核决策点：规则匹配 → 无规则则问用户态服务。
- `service/` — 用户态服务 **RingSealSvc.exe**（SCM）：连驱动通信口、
  分发弹框、规则持久化与向内核同步、剪贴板管控、写日志、对 CLI 的管道服务。
- `popup/` — 弹框程序 **RingSealPop.exe**（服务按需拉起）：火绒式提示窗，
  一次待决访问给出六种选择（放行本次/禁止本次/放行此软件全部/禁止此软件
  全部/仅允许此目标/永久禁止此目标），选择回执给服务。
- `cli/` — 命令行 **RingSealCli.exe**：查规则、增删规则、看日志、看某软件
  访问过哪些目标（文件夹/IP）。
- `common/` — **跨内核/用户态的契约层**：`RsProto.h`（消息结构，两态共用，
  内核侧先定义 `RS_KERNEL` 再包含）+ 便携核心（`RsRules.*` 规则模型与匹配、
  `RsLog.*` 日志）——纯 C11，同一份代码在 WDK/MSVC 与 gcc 下都要编译。
- `tests/` — 便携核心的单元测试（gcc；`make -C tests`）。
- `.github/workflows/ci.yml` — 全部编译验证（见下节）。

## 怎么编译和测试

编译验证面有两道：**容器快速反馈**（派生镜像）+ **GitHub CI**（验收权威）。

agent 与 verify 容器跑派生镜像（`.orchestrator/agent.Dockerfile`：gcc/make + mingw-w64）：

| 改了什么 | 容器里的自查命令 | 语义 |
|---|---|---|
| `common/`、`tests/` | `make -C tests` | verify 硬门（与 CI 的 ubuntu-tests 同一命令） |
| `service/`、`popup/`、`cli/` | `x86_64-w64-mingw32-gcc -fsyntax-only -std=c11 -Icommon -Wall <file>` | 快速语法自查，非权威（mingw 头与 MSVC 有细微差） |
| `driver/` | 无——WDK 只存在于 Windows，容器编不了 | 只能等 GitHub CI |

GitHub CI（`.github/workflows/ci.yml`，验收权威）：

| job | 内容 |
|---|---|
| `ubuntu-tests` | `make -C tests`（gcc：便携核心测试） |
| `windows-driver` | MSBuild `driver/RingSeal.vcxproj`（windows-2022 runner，WDK 工具集，x64 Release） |
| `windows-user` | MSBuild `service/`、`popup/`、`cli/` 三个 vcxproj（v143，x64 Release） |

改工程文件（vcxproj/Makefile）与改 C 源文件同权重：工程文件坏了，CI 就是编不过。

## 代码生成

无。

## 依赖

标准库优先。本仓的全部能力面（minifilter 的 fltmgr、网络的 WFP/Fwpsp、
用户态的 Win32 API）都是 Windows 系统自带，**不引第三方库**。真遇到非引
不可的（官方出品、或社区广泛使用且积极维护），在 issue 里立项说明，收尾
消息点名：依赖、版本、为什么、放弃的备选；这类改动停人工合并位。

## 约定

- C11。文件内用空格缩进（4），编码 UTF-8（源文件含中文注释可以，注意
  MSVC 源文件默认编码：需要时加 `/utf-8` 编译选项）。
- **内核态（driver/）铁律**：禁 CRT（内存 `RtlCopyMemory`/`RtlZeroMemory`、
  字符串 `RtlStringCch*`、分配 `ExAllocatePool2` 非分页 + 池标签 `RS_TAG`）、
  禁浮点；DISPATCH_LEVEL 可达路径禁可分页内存与等待；每条错误分支必须有
  清理（释放/解注册），泄漏即蓝屏级缺陷。
- 用户态组件只用 Win32 API（不引 C++/CLR）；句柄、内存每条错误分支都要
  有清理；常驻线程必须有明确退出路径。
- **common/ 是契约层**：`RsProto.h` 的结构字段只加不改不删；`RsRules` 的
  匹配语义（精确/前缀/通配、忽略大小写、首条命中、次序优先）变更时，
  driver/ 的内核等价实现必须同一改动同步，tests/ 先红后绿。
- 规则持久化行格式（TAB 分隔，字段序：动作 类别 进程 目标 标志）与
  命名常量以 `common/RsRules.h` 头注释为准。
- 内核侧模块前缀 `K`（KRules/KLog/KComm/KProcess），用户态前缀 `Rs`。

## 文档

本仓当前无用户文档层（阶段目标＝可编译的 v1 骨架，无「怎么用」的读者）。
只维护本 CLAUDE.md 与 issue 正文；产品成型后按编排器文档标准再建 `docs/`
用户层（届时此节同步改）。
