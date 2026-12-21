按 issue 实现。动手前先读 CLAUDE.md 和 issue 正文，不清楚的先在 issue 里问，不要猜。

- 本仓是 **C 语言**（Windows 内核驱动 + 用户态组件）。组件边界、目录、
  硬约束（内核态禁 CRT 等）都在 CLAUDE.md「项目结构」「约定」两节——先读再写。
- **本地容器没有 C 编译器**（Debian 基础镜像，无 gcc/MSVC/WDK）：不要在容器里
  尝试编译，也找不到编译命令。编译验证由 PR 的 GitHub CI 把关（ci.yml 三个
  job：ubuntu-tests / windows-driver / windows-user）。收尾前把 issue「怎么算
  做完」的自查清单过一遍；attempt 失败会带回 CI 日志，照它修。
- 便携核心（common/）的语义由 tests/ 锁住：改 common/ 必须同一改动补/改
  tests/ 的测试，`make -C tests` 在 ubuntu-tests job 上全绿才算完。
- 跨内核/用户态的契约（common/RsProto.h 的消息结构）：issue 没授权就别动；
  授权了也只加字段、不改名、不删除、不换语义。
- 只做 issue 要求的事：不顺手重构、不顺手改格式、不引入新依赖（WDK/Win32
  系统自带面之外的东西都是依赖，见 CLAUDE.md「依赖」节）。
- 驱动代码每条错误分支都要有清理路径（释放、关句柄、解注册）——泄漏在
  驱动里是蓝屏级问题，审核必驳。
