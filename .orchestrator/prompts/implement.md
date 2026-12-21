按 issue 实现。动手前先读 CLAUDE.md 和 issue 正文，不清楚的先在 issue 里问，不要猜。

- 本仓**语言分栈**：driver/、service/、common/ 是 C；popup/、gui/、ui-base/
  是 C++17 + Dear ImGui（UI 层，所有者裁定）。组件边界、硬约束（内核态禁
  CRT、UI 风格基线等）都在 CLAUDE.md「项目结构」「约定」两节——先读再写。
- **容器里的编译反馈面**（派生镜像带 gcc/make/mingw）——收尾前自查，别把
  低级错留给 CI：
  - 改了 common/ 或 tests/：`make -C tests` 是 verify 硬门，红了自己当场修；
  - 改了 service/：`x86_64-w64-mingw32-gcc -fsyntax-only -std=c11 -Icommon -Wall <file>`
    做快速语法自查（fltuser.h 等 WDK 头 mingw 没有，缺头文件记一句跳过）；
  - 改了 popup/、gui/、ui-base/（C++）：`x86_64-w64-mingw32-g++ -fsyntax-only
    -std=c++17 -Icommon -Ithird_party/imgui -Wall <file>`；
    自查均非权威：mingw 头与 MSVC 有细微差，验收仍是 windows-user job；
  - 改了 driver/：容器里编不了（WDK 只在 Windows CI）——按 CLAUDE.md 约定写，
    编译红由 attempt 的 CI 日志带回，照它修。
- 便携核心（common/）的语义由 tests/ 锁住：改 common/ 必须同一改动补/改
  tests/ 的测试，`make -C tests` 全绿才算完。
- 跨内核/用户态的契约（common/RsProto.h 的消息结构）：issue 没授权就别动；
  授权了也只加字段、不改名、不删除、不换语义。
- `.github/`（CI 工作流）与 CLAUDE.md 受保护：issue 里要动它们的，那是人
  的活，在收尾消息里列出来交回，不要自己改。
- 只做 issue 要求的事：不顺手重构、不顺手改格式、不引入新依赖（CLAUDE.md
  「依赖」节登记的 UI 层三件之外，一切新东西都是依赖，issue 立项再说）。
- 驱动代码每条错误分支都要有清理路径（释放、关句柄、解注册）——泄漏在
  驱动里是蓝屏级问题，审核必驳。
- UI 层改动遵守 CLAUDE.md「UI 风格基线」三条（字体/间距圆角配色/微动效），
  风格常量只认 ui-base/RsTheme.h，不在业务窗口里散写魔法数。
