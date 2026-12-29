# RingSeal

Windows 内核级权限管控工具（内核与服务为 C，界面层 C++/Dear ImGui）。

- **联网管理**：按软件精确控制可访问的域名/IP——规则目标可写 ip:port、纯 IP
  （任意端口）或域名（服务侧解析展开成等价 IP 规则，入库时一次性快照）；弹框时
  可放行此软件全部访问、仅允许该目标、或禁止该目标。
- **文件读写管理**：按软件控制能读/写/修改哪些文件与目录，可查看指定软件
  正在访问哪些文件夹。
- **剪贴板管控**：系统剪贴板接管开关 + 内建剪贴板，记录哪些软件在访问剪贴板；
  用户主动 Ctrl+V 放行并记日志。
- **弹框确认**：每次待决访问由用户在弹框中选择放行或禁止。

## 状态

v1 目标：**可编译**（内核驱动 + 用户态服务 + 弹框/主界面）。编译验证在
GitHub CI；结构与硬约束见 [CLAUDE.md](CLAUDE.md)。

## 结构

| 目录 | 内容 |
|---|---|
| `driver/` | 内核驱动 RingSeal.sys（minifilter 文件管控 + WFP 网络管控，C） |
| `service/` | 用户态服务 RingSealSvc.exe（通信、规则、剪贴板、日志，C） |
| `popup/` | 弹框 RingSealPop.exe（C++/Dear ImGui） |
| `gui/` | 主界面 RingSealGui.exe（C++/Dear ImGui） |
| `ui-base/` | UI 基座：DX11 壳、字体/图标加载、Parsec 级风格基线（popup/gui 共用） |
| `common/` | 跨内核/用户态契约与便携核心（含单元测试锚定的语义，C） |
| `tests/` | 便携核心单元测试（gcc） |

## 第三方与署名

- **Dear ImGui**（MIT）——界面渲染，vendored 于 `third_party/imgui/`。
- **FreeType**（FTL）——字体光栅化，vendored 于 `third_party/freetype/`。
- **Font Awesome Free**——界面图标字体，vendored 于 `third_party/fontawesome/`。
  Icons 许可 [CC BY 4.0](https://creativecommons.org/licenses/by/4.0/)，
  字体许可 SIL OFL 1.1；署名原件见 `third_party/fontawesome/LICENSE.txt`，
  主界面「关于」页内同步署名。
