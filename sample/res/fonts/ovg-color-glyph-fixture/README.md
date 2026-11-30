# OVG 彩色字形回归夹具

[`OvgColorGlyphFixture.ttf`](OvgColorGlyphFixture.ttf) 是用于 OVG 彩色字形回归的单 face
静态 TrueType 字体，族名为 `OVG Color Glyph Fixture`。字形由同目录的生成脚本
直接用坐标绘制，不使用系统字体、第三方字体、图像或其他输入素材。字体、脚本和
本说明按仓库的 MIT 许可发布，见同目录的 [`LICENSE.txt`](LICENSE.txt)。

## 字形和像素取样

坐标以各字形的原点和基线为准，Y 向上。字体为 1000 UPEM；`A` 的 advance 为 600，
右侧边距为 −300，三个 Emoji 的 advance 均为 1000。可见墨迹外接框均为
`(100, 0)–(900, 700)`：64 px 下理论宽度为 51.2 px，400 px 下为 320 px，跨过 OVG
现有的 256 px 墨迹宽度阈值。取样时应相对字形原点换算坐标，不贴近边缘取样。

| 字符／glyph（GID） | `glyf` 基础轮廓 | 正文绘制和建议取样点（字体单位） |
| --- | --- | --- |
| U+0041 `A`（1） | 有，带孔的几何字母 | 无 COLR 记录，按正文色绘制；`(200, 100)` 为实心笔画，`(500, 425)` 为空洞。 |
| U+1F603 `emojiLayers`（3） | 有，矩形 | COLRv0：红底、蓝色块 `(300, 200)–(700, 500)`。取 `(200, 100)` 红、`(500, 350)` 蓝。 |
| U+1F600 `emojiGradient`（2） | 有，矩形 | COLRv1：从 `x=300` 的红到 `x=700` 的蓝，两侧 PAD；绿色块 `(400, 200)–(600, 440)`。取 `(200, 100)` 红、`(800, 100)` 蓝、`(500, 320)` 绿。 |
| U+1F604 `emojiEmpty`（4） | **无**，`loca` 起止相等 | COLRv1：绿底、蓝色块 `(550, 350)–(800, 600)`。取 `(200, 100)` 绿、`(675, 475)` 蓝。 |

CPAL 只有一组不透明颜色，索引依次为红 `#FF0000`、蓝 `#0000FF`、绿 `#00FF00`。
两个 COLRv1 字形的 clip box 均等于墨迹外接框；U+1F600 的线性渐变三个锚点分别为
`(300, 0)`、`(700, 0)`、`(300, 700)`。表的版本号为 1，U+1F603 只放在兼容的
v0 基础记录及图层数组里，不重复写入 v1 paint 列表。

用于检验绘制顺序的 `A😀` 不依赖字偶距（OVG 正文整形关闭 `kern`）。
第二字形原点位于 `x=600`，整组 advance 为 1600，墨迹的 X 区间在 `[700, 900]`
重叠。以 `A` 原点为准，`(760, 70)` 落在 `A` 右腿和后画的 U+1F600 不透明红色
区域内；例如 run 从屏幕 `x=24` 开始时，可在
`(24 + 0.76 × em_px, baseline − 0.07 × em_px)` 验证红色覆盖黄色的 `A`。

## 复生成和校验

使用仓库现有的 `out/designer-font/deps` 中的 FontTools 4.61.1。从仓库根目录运行
（Bash）：

```sh
export PYTHONPATH=out/designer-font/deps
python sample/res/fonts/ovg-color-glyph-fixture/regenerate.py
python sample/res/fonts/ovg-color-glyph-fixture/regenerate.py --check
```

无需网络、系统字体或新增运行时依赖。脚本固定 `head` 的创建与修改日期为
2023-12-16 00:00:00 UTC。`--check` 校验字体表校验和、cmap、轮廓和 advance、
混合 COLR/CPAL 记录以及 SHA-256，并在内存中重建核对字节一致性，不写磁盘。

- 文件大小：1948 字节
- GPU 回归：构建 `ovg_color_glyph_test` 和 `vgui_color_glyph_test` 后运行 `ctest --test-dir <构建目录> -R '^(ovg|vgui)_color_glyph_gpu$' -V`。同一组断言分别走 OVG 和 VGUI 的 SDL3 后端；还检测保序、裁剪、预算降级、提交失败和缓存清理。旧 OVG 在 400 px 的保色断言预期失败。退出码 1 表示断言失败，2 表示夹具或探针出错，77 表示无可用 SDL 视频／Vulkan 设备或必要的渲染格式。
- SHA-256：`f1fa6a2202527fba1bba0fa60b57222046d85a76ac8d0ba8d21b3847d4662036`
- API 核对（2026-11-30）：[FontTools 4.61.1 发布说明](https://github.com/fonttools/fonttools/releases/tag/4.61.1)
  （2025-12-12）、同版 [`FontBuilder`](https://github.com/fonttools/fonttools/blob/4.61.1/Lib/fontTools/fontBuilder.py)
  和 [`colorLib.builder`](https://github.com/fonttools/fonttools/blob/4.61.1/Lib/fontTools/colorLib/builder.py)
  源码、已安装源码和 [OpenType 1.9.1 COLR 规范](https://learn.microsoft.com/en-us/typography/opentype/spec/colr)。
