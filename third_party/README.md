# third_party — vendored 第三方源对账基准

本目录是 RingSeal 全部第三方代码的落位（CLAUDE.md「依赖」节登记的 UI 层三件）。
**升级任何一件都需单独立项**；升级时以本文件的版本 tag 为对账基准。

## 清单

| 目录 | 上游 | 版本（固定 tag） | license | 裁剪说明 |
|---|---|---|---|---|
| `imgui/` | github.com/ocornut/imgui | **v1.93.1**（master 分支 release tag，非 docking） | MIT（`imgui/LICENSE.txt`） | 只留核心源 + `backends/` 的 win32/dx11 两件 + `misc/freetype/` 胶水；examples/docs/其他后端未 vendor。`imconfig.h` 有一处 RingSeal 定制：`IMGUI_ENABLE_FREETYPE` 打开（升级 imgui 时此定制须重新打上）。 |
| `freetype/` | github.com/freetype/freetype | **VER-2-13-3** | FTL/GPLv2 双许可（`freetype/LICENSE.TXT`、`FTL.TXT`、`GPLv2.TXT`） | 只留 `include/` 与以下 `src/` 子目录：autofit/base/cff/gzip/psaux/pshinter/psnames/sfnt/smooth/truetype——按 TTF/OTF 光栅化最小集裁剪（bdf/pcf/pfr/type1/cid/type42/sdf/svg/cache/lzw/winfonts 未 vendor）；`include/freetype/config/ftmodule.h` 相应裁剪为最小模块表（RingSeal 定制，升级 freetype 时须同步核对）。 |
| `fontawesome/` | github.com/FortAwesome/Font-Awesome | **6.7.2**（web 包 `fa-solid-900.ttf`） | CC BY 4.0（`fontawesome/LICENSE.txt`） | 只 vendor solid 的 TTF；署名挂点在 gui 关于页与 README（issue #10/#9 落文字）。`IconsFontAwesome6.h` 来自 juliettef/IconFontCppHeaders（zlib license，`fontawesome/IconFontCppHeaders-license.txt`），ICON_FA_* 常量与 6.x 字体配套。 |

## 为什么要 vendored

UI 层两进程（popup/gui）+ ui-base 共用 Dear ImGui 渲染面。vendored 固定 tag
保证 CI 与所有开发机编出同一二进制；升级走单独立项而非顺手 pull。
