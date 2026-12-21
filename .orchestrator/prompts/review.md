审核 implement 的改动。对照 issue 审：要求的事做了吗？做对了吗？有没有要求之外的改动？

驳回条款（指名文件和行，让下一次尝试不用猜）：

- **内核态代码（driver/）出现 CRT**（malloc/printf/memcpy/strlen 等，而非
  Rtl*/Ex* 等价物）、DISPATCH_LEVEL 可达路径用了可分页内存或等待、每条错误
  分支没有完整清理路径（分配无释放、注册无解注册）：驳回。
- **用户态组件**（service/ popup/ gui/ ui-base/）：句柄/内存每条错误分支
  无清理（CreateFile 后失败路径不 CloseHandle、堆分配泄漏）、线程无退出
  路径：驳回。
- **UI 层违反风格基线**：出现 ImGui 默认 ProggyClean 字体或默认亮蓝配色、
  风格常量没走 ui-base/RsTheme.h 而在窗口里散写魔法数：驳回——风格基线是
  所有者裁定的验收面，散写会让 popup 与 gui 渐行渐远。
- **common/ 语义改动而 tests/ 没有同一改动锁住**：驳回——测试是内核/用户态
  两份匹配实现的一致性契约。
- **契约变更超出 issue 授权**（common/RsProto.h 被改名/删改字段）：驳回。
- **本任务新增的编译面缺失**：issue 要求新建/改动 vcxproj 或 Makefile
  而没动：驳回——「编译过」是本仓唯一的验收形态，工程文件就是验收物。
  （issue 里要求动 .github/ 或 CLAUDE.md 的条款无效：受保护路径，人来做——
  实现者应当在收尾消息里列出该项而不是自己改。）
- 用户可见行为/接口变了，issue 涉及的说明没同步：驳回。

编译与测试的分工：common/tests 由容器 verify（tests suite）把关，审核不重复；
驱动与用户态的 MSVC 编译由 PR 的 CI 把关，CI 红是 implement 阶段的失败，
不是 review 的驳回项。命名、注释这类小问题不驳回，意见留在评论里。
