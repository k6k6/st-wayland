# fcft + pixman 迁移结果（2026-11-20）

本记录覆盖当时的文本、矢量、SIXEL 与依赖清理；目前没有 Cairo 切换开关。
当前图像协议已采用 Kitty Graphics，旧 SIXEL 源码与专属测试不再存在。
以下为冻结迁移版本的历史对照，不代表后续优化或本次文档清理重新测得的性能。

早期候选和边界：
- 单独 fcft 文本原型与直接 FreeType 混合原型均未稳定通过原 1.72 ms 整屏目标。
- FreeType 混合原型交错整屏 1.766→1.744 ms，另一长会话 1.711→1.777 ms，
  改善方向不稳定；12 组同视角图像一致，但仍依赖 Cairo 的彩色/变换路径，不是完整替代。
- M1–M3 fcft 混合路径逐字 draw 0.216→0.519 ms，冷页 2.504→4.353 ms；
  用户选择继续迁移，不等于性能验收通过。
- 旧 Cairo / fcft 在 scale 1、2 的格尺寸相同，scale 1.25 为 12×25 / 11×25，
  保留 fcft 整数 advance；部分 emoji 从彩色变单色。
- 原型材料保存在 `~/.cache/st-analysis/migration-ft-m0/accepted/` 与
  `migration-fcft-m1-m3-20261120/`；只用于历史复现，不是生产源码。

### 10.1 实现与依赖

- **M4**：新增 `patch/vec.c`、`patch/vec.h`，使用 FreeType Outline/Stroker 生成 A8 覆盖，
  pixman 完成合成。支持现有路径、曲线、变换、描边端点/连接、虚线、even-odd 裁剪、
  线性渐变、重复图案和 alpha group；覆盖蒙版限制在路径与裁剪的交集。
  `box*.c`、Powerline、下划线/undercurl 已移植，cursor trail 使用 pixman 两个三角形，
  共享覆盖蒙版并排除当前光标。运动学和 damage 恢复逻辑保留。
- **M5**：`ImageList.pixmap` 改为 pixman image。原尺寸直接包装已有像素，不复制数据；
  缩小使用 BOX 面积卷积，放大使用 LINEAR/IMPULSE，分别按轴选择，采样相位精度为 8 bit。
  透明图片用 OVER、不透明图片用 SRC；部分单元格擦除及缓存重建继续按原裁剪规则处理。
- **M6**：删除 `PIXMAN_FCFT_PATCH`、Cairo 类型/调用/依赖、`hb.c/hb.h`、旧 `font2.c/h`，
  删除旧 HB 专属测试。ShmBuffer 由 pixman image 与 VecContext 包装 wl_shm 内存，
  所有包装释放后才 munmap；移除跨 Cairo/pixman 的 flush/dirty 同步及旧绘图状态缓存。
  历史 X11 后端不再参与构建，现已删除。
- 构建直接依赖 fcft、pixman、FreeType、Fontconfig、Wayland client/cursor/protocols、
  xkbcommon。保留直接 `-lfcft` 以适配本机缺少私有 tllist `.pc` 的安装；HarfBuzz 仍由
  fcft 间接使用。`README`、`README.md`、`WAYLAND.md` 和测试脚本已更新。
  `ldd st` 确认没有 Cairo、X11、xcb：原 Cairo 30 项、M3 混合路径 32 项、最终 23 项
  （均含 vdso 和 loader）。实际配置构建、发行包解压后由两份默认配置构建均通过。

### 10.2 回归与像素证据

下列配置通过 ASan + UBSan，并设置 `UBSAN_OPTIONS=halt_on_error=1`：
`render_state` 五种、`history` enabled/minimal × raw/compact、`cursortrail` 五种、
`sixel_cache` 三种、`box_geometry` 四种、`powerline` 三种，以及新增 `vec_test`。
发现并修复了空 VecPath 的零长度 `memcpy(NULL, 0)`，随后相关 sanitizer 重新通过。
`ASAN_OPTIONS=detect_leaks=0` 仍用于沙箱 ptrace 限制，没有将 LeakSanitizer 标为通过。
普通构建另通过 FONT2 四种、fullscreen alpha 七种、键盘、选择快照、blink bounds 和
两档预算的 textrun 缓存测试；未降低已有几何语义断言或放宽测试容差。
真实 Wayland 选择传输集成测试也通过：控制版本因 SIGPIPE 退出，最终版本在读取端
提前关闭后保持运行，随后仍能向正常读取端提供选择文本。
三种 undercurl（CURLY/SPIKY/CAPPED）另各验证 16 个起始列/长度组合，调用真实字形
绘制路径，均产生非空波浪线且 VecContext 状态正常，ASan + UBSan 无错误。

- **矢量原语**：64×48 的独立 Cairo/FreeType 对照中，even-odd 矩形完全相同；
  三角形、曲线描边、椭圆、虚线圆、非均匀变换描边的最大通道差为 10–22/255，
  各图平均通道差不超过 0.218。
- **完整几何 atlas**：868 个 inventory + 18 个 Powerline，覆盖两个尺寸和 normal/bold，
  共 3544 个案例，2508 个逐像素一致；1,972,236 像素中 46,884 个不同。
  最大通道差 72/255，集中于 9×17 的方端斜线连接；小虚线圆最大 68，Powerline 最大 32。
  Octant 的 920 个案例全部一致。检查原图和最大差异放大图后，轮廓、连接和空洞保持，
  FT_Stroker 与 Cairo 的抗锯齿覆盖差异确实存在。修复了极小 Powerline 分离轮廓的
  相反 winding 导致覆盖抵消的问题。
- **Cursor trail**：各启用变体与 Kitty 参考比对 2996 帧，最大角点误差 0 px。
  另外固定时钟、使用真实 `trailupdate/advance/paint` 的八个前后场景角点记录完全一致；
  常规运动最大通道差 7–16/255，合成的小数折叠场景为 68/255，集中在重叠边缘。
  实心内部、当前光标排除区和外边框一致。固定帧证据承担定量比较，避免实时截图的
  采样时刻差异被误算成渲染差异。
- **SIXEL**：独立探针以实际生产缩放函数对照 Cairo GOOD，覆盖不透明/预乘 alpha、
  原尺寸、缩小、放大和非等比缩放：最大通道差分别为 **0 / 1 / 3 / 1**。
  回归额外检查窄白条缩小的面积平均，避免简单双线性导致混叠；部分擦除单元格的
  透明/不透明合成均逐像素一致。

### 10.3 最终同条件测量

证据目录：[migration-fcft-m4-m6-20261120](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/)。
所有计时插桩、合成器、截图驱动均在隔离副本中运行，未加入生产源码。
`production-source/`、`production-sha256.json`、补丁及新增文件保存最终源码；
`benchmark-production-match.json` 核对测量副本除插桩外的运行代码一致。
使用私有 headless Mango、1920×1200@60、209×58 格、当时的 `config.h` 和相同 `code.ansi`。
CPU governor 保持 powersave；没有锁频。性能采样期间没有并发编译或回归测试。

先分别运行原 Cairo、M3 混合路径、最终后端的长会话：各三轮四种负载、15 张截图、
2300 行历史、空闲 6.5 秒及真实虚拟键盘恢复；随后按最终 / Cairo / Cairo / 最终交错复测。
下表为交错复测的按帧加权 draw 均值、每次场景主线程 CPU 均值：

| 场景 | 原 Cairo draw | 最终 draw | 原 Cairo CPU/次 | 最终 CPU/次 |
|---|---:|---:|---:|---:|
| 冷页浏览 | 2.488 ms | 4.440 ms | 179.29 ms | 293.44 ms |
| 同页热刷新 | 1.738 ms | 1.608 ms | 128.25 ms | 121.20 ms |
| 整屏代码刷新 | 1.861 ms | 1.729 ms | 444.92 ms | 422.44 ms |
| 主屏滚动 | 0.982 ms | 0.859 ms | 219.61 ms | 201.44 ms |
| 区域滚动 | 0.915 ms | 0.848 ms | 203.11 ms | 192.40 ms |
| 逐字输出 | 0.256 ms | 0.503 ms | 79.45 ms | 123.04 ms |

整屏/滚动有所改善，但冷页 draw 增加 **78.5%**，逐字 draw 增加 **96.5%**、CPU 增加
**54.9%**。逐字两轮 Cairo 为 0.251 / 0.261 ms，最终为 0.496 / 0.511 ms，均退步。
整屏两轮最终为 1.841 / 1.618 ms，均值 1.729 ms，未稳定达到历史 1.72 ms 目标。
没有通过反复重测选择较好数字覆盖这些结果。

长会话中 M3 → 最终的 draw 为：整屏 1.704 → 1.587 ms、主屏滚动 0.942 → 0.893 ms、
区域滚动 0.730 → 0.719 ms、逐字 0.300 → 0.285 ms；这只是一次顺序运行的观察，
不足以宣称移除 Cairo 带来稳定的相同比例收益。

长会话空闲后的内存和输入恢复：

| 指标 | 原 Cairo | M3 混合路径 | 最终后端 |
|---|---:|---:|---:|
| RSS | 52.727 MiB | 47.746 MiB | 46.246 MiB |
| PSS | 24.710 MiB | 19.900 MiB | 19.826 MiB |
| 随后 1 秒主线程 CPU | 0 ns | 0 ns | 0 ns |
| 注入 z 后恢复绘制 | 通过 | 通过 | 通过 |

最终相对原 Cairo 的 PSS 减少 4.884 MiB；单独 M4–M6 相对 M3 仅减少约 0.074 MiB。
这是加载多类字体和几何/SIXEL 后的一次会话，不能替代原计划 26.36 MiB RSS 场景。
交错负载的请求缓存峰值为 Cairo 2,804,504 B、最终 949,560 B；统计范围仍不包括 fcft
普通 glyph、字体对象、固定槽表和分配器开销。

### 10.4 同视角结果与最终状态

三侧各保存 15 张 1920×1200 原图。**最终与 M3 的全部文本、背景、历史、空闲、输入恢复
以及原尺寸 SIXEL 场景逐像素一致**。本轮新增差异为：geometry 1084 像素/最大通道差 5，
完整 geometry demo 当前视口 1942/31，Powerline demo 1439/5。demo 超出窗口的内容由
10.2 的完整 atlas 补足。原 Cairo 与最终的文本差异沿用 M1–M3 的字体选择与抗锯齿变化，
包括 emoji 部分彩色变单色；本轮没有将它们标为已修复。

SIXEL 场景相对原 Cairo 的 487 个差异像素全部在标题文字，图片区域一致。
`cursortrail_demo.py` 另通过隔离 wrapper 运行原脚本，分别捕获 block/bar/underline
第二次移动后的相同视口；实时截图只用于目视检查，因合成器调度不同不做像素相等声明。
已检查 geometry/Powerline/undercurl 及 trail 的前后图，定量差异见 atlas 与固定帧探针。

- [完整几何 atlas](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/geometry-comparison.png)
- [最大几何差异放大](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/geometry-largest-differences.png)
- [Powerline demo 前后](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/compare-m3-powerline-demo.png)
- [Cursor trail 固定帧对照](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/trail-evidence/overview.png)
- [最终测量与像素数据](/home/kong/.cache/st-analysis/migration-fcft-m4-m6-20261120/summary-final.json)

**M4–M6 实施和上述功能验证完成；原性能验收 仍未通过。** 后续性能工作应针对冷词
shaping/光栅化与逐字输出缓存命中成本，再按相同场景复测。当前不再保留可切换的 Cairo
路径；重现前后比较使用归档中的独立源码，不需要向生产代码重新引入迁移开关。
