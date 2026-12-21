按 issue 实现。动手前先读 CLAUDE.md 和 issue 正文，不清楚的先在 issue 里问，不要猜。

- 本仓是 **C 语言**（Windows 内核驱动 + 用户态组件）。组件边界、目录、
  硬约束（内核态禁 CRT 等）都在 CLAUDE.md「项目结构」「约定」两节——先读再写。
- **容器里的编译反馈面**（派生镜像带 gcc/make/mingw）——收尾前自查，别把低级错
  留给 CI：
  - 改了 common/ 或 tests/：`make -C tests` 是 verify 硬门，红了自己当场修；
  - 改了 service/、popup/、cli/：对每个改动的 .c 跑
    `x86_64-w64-mingw32-gcc -fsyntax-only -std=c11 -Icommon -Wall <file>`
    做快速语法自查（非权威：mingw 头与 MSVC 有细微差，验收仍是 windows-user job）；
  - 改了 driver/：容器里编不了（WDK 只在 Windows CI）——按 CLAUDE.md 约定写，
    编译红由 attempt 的 CI 日志带回，照它修。
- 便携核心（common/）的语义由 tests/ 锁住：改 common/ 必须同一改动补/改
  tests/ 的测试，`make -C tests` 全绿才算完。
- 跨内核/用户态的契约（common/RsProto.h 的消息结构）：issue 没授权就别动；
  授权了也只加字段、不改名、不删除、不换语义。
- 只做 issue 要求的事：不顺手重构、不顺手改格式、不引入新依赖（WDK/Win32
  系统自带面之外的东西都是依赖，见 CLAUDE.md「依赖」节）。
- 驱动代码每条错误分支都要有清理路径（释放、关句柄、解注册）——泄漏在
  驱动里是蓝屏级问题，审核必驳。
