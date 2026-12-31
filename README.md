# SubD Reverse · Autodesk Alias 逆向还原工具

拿到一组由 SubD 转出的 NURBS 曲面，想再还原回可调状态？**SubD Reverse** 可以从这些曲面重建控制点，生成能继续编辑的原生 SubD 模型。

即使模型已经开孔、裁切，甚至被删去了用不到的部分，也可以完美还原。

**[⬇️ Alias 2027.1+（Python）](https://github.com/VODIAC/AliasPlugin_SubDReverse/releases/download/v0.6.5/alias_subd_reverse.py)**　·　**[⬇️ Alias 2024+（C++）](https://github.com/VODIAC/AliasPlugin_SubDReverse/releases/download/v0.6.5.1/alias_subd_reverse.plugin)**　·　**[🗒️ 查看更新记录](https://github.com/VODIAC/AliasPlugin_SubDReverse/releases)**　·　**[💻 功能演示](https://www.bilibili.com/video/BV1x8UYzkEEv)**

> 最新版本适用于 Alias 2027.1 及以上，免安装、加载即用。请从上方**下载链接**获取 `alias_subd_reverse.py`。此外，如果你只有2024以上的老版本，可以去上方**更新记录**里找到0.6.5.1版本Plugin文件，也可以用，安装方法一样。

## 📦 安装与打开

1. 下载 `alias_subd_reverse.py`，在 Alias 顶部菜单的 Utilities 中打开 **Plug-in Manager**。
2. 点击 **＋**，选择下载的 Python 文件，启用 **SubD Reverse**插件。
3. 在 Palette 的 Subdivision 栏，找到带小三角的工具图标。**长按图标**即可在三个命令之间切换。核心功能是其中的SubD Reverse命令。

## 🧭 该用哪个工具？

| 我想做什么 | 命令 |
| --- | --- |
| 把一组 NURBS 曲面还原成可编辑的 SubD | [SubD Reverse](#reverse) |
| 修剪 SubD 时，避免裁切后边缘残缺、破洞 | [SubD Trim Repair](#trim) |
| 把空间曲线一键投到 SubD 上，避开背面 | [SubD Project](#project) |

<a id="reverse"></a>

## 🔄 SubD Reverse · 逆向还原

### 完整、未修剪的曲面

1. 启动 **Sd Rev**，选中要还原的曲面，按 **空格**或点击 **Accept**。
2. 检查彩色高亮。识别正确就直接继续，有误的地方可以手动增减。
3. 再按一次 **空格**生成 SubD。第一次建议保留 **Keep Originals**，方便对照原曲面检查轮廓和折痕。

### 已经修剪过，或混有其他曲面

例如，拿到一个已经开孔的车门框，周围还连着几张后期补的面。勾选 **Auto Recover** 后，可以直接选整个对象，省去逐张挑面和手动反修剪的步骤。

1. **选整个对象 → Accept**。插件在副本上解除修剪，按 G0 位置连续性分组，并用多色着色方便辨认。G0 表示边界在公差内接得上，接缝处可以有折角。
2. **点选需要还原的组 → Accept**。可选多组。插件会清理重复面，进入高亮预览。
3. **检查高亮 → 空格生成**。插件会尝试恢复原来的孔洞和裁切轮廓，再将未选中的曲面按原修剪状态与新 SubD 一起打组。

> **怎么判断该选哪些组？** 选原本属于 SubD 的部分。后期补面等需要保持 NURBS 的部分可以不选。G0 只判断边界是否相接，最终范围由你确认。

### 看懂高亮，手动修正

点击视口右下角的类别按钮，再点选或框选。**左键切换，中键添加，右键移除**。也可以按住 Shift 添加、Ctrl 移除。

| 按钮 | 高亮代表什么 | 什么时候改 |
| --- | --- | --- |
| **Pole** | 极点附近需要一起识别的面片 | 多条边汇聚处的面片被漏选或多选 |
| **Merge** | 还原时需要合并的分割边 | 一块完整的面被拆成了几块，或本该保留的边被合并 |
| **Crease** | 需要保留的折痕边 | 圆滑过渡处被标成锐边，或硬折角没有标出 |
| **Exposed** | 外露、缺损的开放边界 | 删面留下的缺口需要向外延伸 |
| **Hole** | 可尝试补面的规则孔洞边界 | 需要补齐的缺口被当成外露边 |

**Exposed 和 Hole 怎么选？** 想沿缺口继续往外推控制点，选 Exposed。想把一圈规则缺口补起来，选 Hole。原模型上通过修剪做出的设计孔，建议用 Auto Recover 恢复原裁切轮廓。

<details>
<summary><strong>⚙️ 面板选项、撤销与编辑记忆</strong></summary>

- **Keep Originals**（默认开）保留输入曲面。关闭后，成功生成时会删除原始输入，使用 Auto Recover 时也一样。
- **Extend Exposed Edges**（默认开）尝试沿缺损边缘向外补两排控制点，让细分后的曲面尽量贴合输入边界。当四边面能形成清晰外轮廓时，会尽量收在轮廓内。两者冲突时优先保证边缘贴合。
- **Auto Recover**（默认关）增加按组筛选和恢复修剪的步骤。完整的未修剪曲面通常不用开。
- **Highlight Control** 可显示被遮挡的高亮线（Show Hidden Lines）、只显示当前编辑类别（Active Category Only），也可以调整高亮线宽。
- **Customize Colors** 可分别调整五类高亮颜色。面板的 Reset 可恢复默认颜色和选项。
- **撤销** 操作中用 Undo All 放弃本轮修改。刚生成后可以用 Ctrl+Z 撤销本次生成。
- **编辑记忆** 生成时会记住手动修正。再次识别匹配的输入时，可以接着上次的结果改。切换文件或关闭 Alias 后缓存会清空，记录不会写进模型的 Construction History。

</details>

<a id="project"></a>

## 🎯 SubD Project · 跨面投影

一条线绕过圆角、从正面延伸到侧面时，用固定方向投影往往要反复转视角，还容易在背面多出一条线。**SdProj** 会沿曲线寻找附近合适的面，按各处的局部法向分段投影。

1. 启动 **SdProj**，选中一个 **SubD 对象**，点击 **Accept**。
2. 点选或框选一条或多条**独立空间曲线**，再次点击 **Accept**。
3. 完成后检查生成的面上线（Curve on Surface，简称 **COS**）。投影过程中可按 **Esc** 中断。

投影会清理多余的短线头。遇到薄壁、紧贴的双层面或急转弯，建议转到侧面检查一次落点和跨面接缝。

<a id="trim"></a>

## ✂️ SubD Trim Repair · 修剪前自动修线

明明看着连成了一圈，修剪后却缺了一块？放大接缝，有时会发现极短的碎线，或一条 COS 在离面边界还差一点的位置停住了。

1. 启动 **SdTrim**，选中已有 COS 的 SubD 对象或它的边。
2. 插件会检查短于 **0.1 mm** 的小线段，清理多余线头，尝试把断线延伸到面边界，并合并可连接的线段。
3. 像使用 Alias 原生 Trim 一样，在视口选择区域，再用右下角按钮决定**保留、移除或分开**。完成后自动刷新显示。

**只有空间曲线？** 先用 SdProj 生成 COS，再用 SdTrim 选区修剪。**已经有 COS？** 直接用 SdTrim 即可。

---

## 💡 使用建议

逆向还原最适合原本由 SubD 转出的 NURBS 面片。大量缺面、任意拼接的曲面或很大的断口，都可能缺少足够的几何信息。建议先保留原件，重点检查外轮廓、孔洞和锐边，再决定是否替换。

遇到问题，欢迎[提交 Issue](https://github.com/VODIAC/AliasPlugin_SubDReverse/issues)。附上 **Alias 版本、使用的命令、操作步骤和出错位置截图**，如果能提供只保留问题区域的样例文件，就更容易复现。

也可以联系我的微信vodivodi，可以加群问问题、也欢迎交流Alias开发🍻🍻

