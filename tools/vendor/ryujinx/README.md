# Ryujinx shader translator (vendored subset)

Three projects from Ryujinx 1.3.2, unmodified except `Ryujinx.Common/TitleIDs.cs` (the game ID entry was switched to this fork's
target, Ring Fit Adventure): `Ryujinx.Graphics.Shader`, `Ryujinx.Common` and `Spv.Generator`.
The shader translation tool in `dm/gfx/tools/dmsh_xlate` references them to translate the original Switch shaders to SPIR-V.
License: MIT, see `LICENSE.txt`. Upstream: <https://github.com/Ryubing>.

Ryujinx 1.3.2 的三个项目，除 `Ryujinx.Common/TitleIDs.cs`（游戏 ID 条目已改为本 fork 的目标《健身环大冒险》）外未做修改：
`Ryujinx.Graphics.Shader`、`Ryujinx.Common`、`Spv.Generator`。
`dm/gfx/tools/dmsh_xlate` 的着色器翻译工具引用它们，把 Switch 原版着色器翻译成 SPIR-V。许可证 MIT，见 `LICENSE.txt`。
