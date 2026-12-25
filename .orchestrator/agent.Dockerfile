# RingSeal 的派生 agent 镜像（owner 2026-12-21 指示补上）：给容器加 C 的快速
# 反馈面，避免低级语法错也要等一轮 GitHub CI。
#
# 覆盖边界（与 pipeline.yaml 头注、CLAUDE.md「怎么编译和测试」一致）：
#   - gcc/make：便携核心（common/ + tests/）的硬门——verify 的 tests suite
#     与 CI 的 ubuntu-tests 跑同一命令，零分歧；
#   - mingw-w64：用户态组件（service/popup/gui/ui-base）的快速语法自查
#     工具（-fsyntax-only，非权威——MSVC CI 仍是验收）；
#   - 驱动（driver/）：容器里永远编不了（WDK 只存在于 Windows），CI-only。
#
# ── apt 渠道：在【渠道切换块】里二选一，改完重新构建即可 ──────────────
# 为什么不用 --build-arg 传渠道：编排器的镜像 tag = sha256(Dockerfile 文件
# 字节 + 基础镜像 ID)（orchestrator internal/activities/projectimage.go），
# ARG 值不进哈希——同一文件不同渠道会撞同一个 tag，先编的赢、后编的被
# ensureProjectImage 静默忽略。渠道写进文件＝换渠道必改文件＝tag 必然分叉，
# 两个渠道天然两个镜像。手动预建（docker build 到编排器算的 tag）时也是
# 同一规则：一份文件只代表一个渠道。
#   渠道 official：源还原为 deb.debian.org 官方（基础镜像 build-agent
#     时烙的 aliyun 做逆向还原）。
#   渠道 aliyun（当前）：保留基础镜像的 aliyun 源不动（受限网络下载快）。
#
# 规则见编排器文档「项目自带镜像」：以 ARG AGENT_IMAGE 开头、装完切回
# USER agent。层缓存纪律（owner 2026-12-20 定规）：新增工具一律在文件尾部
# 追加新层，不动已有层——旧层原样命中缓存，只构建新层（注释行不进 Docker
# 指令流，改注释不破层缓存）。
ARG AGENT_IMAGE
FROM ${AGENT_IMAGE}

# 【渠道切换块】当前 = aliyun：基础镜像的 aliyun 源原样使用，不做还原。
# 换回 official 时恢复还原段：
#   RUN if [ -f /etc/apt/sources.list.d/debian.sources ]; then \
#         sed -i 's@https://mirrors.aliyun.com@https://deb.debian.org@g' /etc/apt/sources.list.d/debian.sources; \
#       fi \
#    && apt-get update \
#    && apt-get install -y --no-install-recommends gcc make libc6-dev gcc-mingw-w64-x86-64 \
#    && rm -rf /var/lib/apt/lists/* \
#    && gcc --version \
#    && make --version \
#    && x86_64-w64-mingw32-gcc --version
USER root
RUN apt-get update \
 && apt-get install -y --no-install-recommends gcc make libc6-dev gcc-mingw-w64-x86-64 \
 && rm -rf /var/lib/apt/lists/* \
 && gcc --version \
 && make --version \
 && x86_64-w64-mingw32-gcc --version
USER agent

# mingw C++ 前端（2026-12-25 补，follow-up #17 判定立项）：CLAUDE.md 给
# popup/gui/ui-base 规定的快速语法自查命令是 x86_64-w64-mingw32-g++，
# 首版装配只装了 C 前端（gcc-mingw-w64-x86-64），g++/cc1plus/libstdc++
# 缺失、命令在容器里不可用。按上面的缓存纪律追加新层：旧层原样命中。
USER root
RUN apt-get update \
 && apt-get install -y --no-install-recommends g++-mingw-w64-x86-64 \
 && rm -rf /var/lib/apt/lists/* \
 && x86_64-w64-mingw32-g++ --version
USER agent
