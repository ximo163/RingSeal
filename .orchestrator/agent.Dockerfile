# RingSeal 的派生 agent 镜像（owner 2026-12-21 指示补上）：给容器加 C 的快速
# 反馈面，避免低级语法错也要等一轮 GitHub CI。
#
# 覆盖边界（与 pipeline.yaml 头注、CLAUDE.md「怎么编译和测试」一致）：
#   - gcc/make：便携核心（common/ + tests/）的硬门——verify 的 tests suite
#     与 CI 的 ubuntu-tests 跑同一命令，零分歧；
#   - mingw-w64：用户态组件（service/popup/cli）的快速语法自查工具
#     （-fsyntax-only，非权威——MSVC CI 仍是验收）；
#   - 驱动（driver/）：容器里永远编不了（WDK 只存在于 Windows），CI-only。
#
# 基础镜像的 apt 源已在 build-agent 时指向 aliyun（https 烙入），此层直接继承。
# 规则见编排器文档「项目自带镜像」：以 ARG AGENT_IMAGE 开头、装完切回 USER agent；
# 层缓存纪律：本文件目前只有这一个 RUN 层，新增工具往尾部追加层，不动已有行。
ARG AGENT_IMAGE
FROM ${AGENT_IMAGE}

USER root
RUN apt-get update \
 && apt-get install -y --no-install-recommends gcc make libc6-dev gcc-mingw-w64-x86-64 \
 && rm -rf /var/lib/apt/lists/* \
 && gcc --version \
 && make --version \
 && x86_64-w64-mingw32-gcc --version
USER agent
