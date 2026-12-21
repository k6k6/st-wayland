# SHM、滚动与历史压缩对照（2026-11-19）

这是旧 Cairo 阶段的冻结测量；当前后端已改用 fcft + pixman。
原始分析：209×58、2000 行完整历史约 8.36 MB；每块 SHM 约 8.4–8.7 MB。
字体 mmap 的大部分是可共享 clean 文件页，不能仅通过压低 RSS 声称减少系统内存。
早期 94×52、300 次刷新 + seq 300k 的 CPU 从 513→283 ms，commit 340→187；
这与以下重建基线的场景不同，不能混用绝对值。

## 已接受的 P1/P2/P3 实测


P1、P2、P3 均已写入代码。以下前后数据来自同一台机器、同一个私有 mango
会话；保留工作树 `config.h`（`cursortrail=1`、`decay={100,300}`、threshold=3、alpha=0.85），
1920×1200@60、209×58 格。基线为 `195d835` 加同一份用户配置。
本节是重建基准后的独立对照，不把第 3 节的旧绝对耗时直接当成新的 before。

### 5.1 P1：释放空闲缓冲、跳过画面不变的帧

`wl.c` 的 `trimbuffers()` 只释放已被合成器 release、且不在绘制中的缓冲。
最后一块在停止绘制 5 秒后也释放；没有上一帧缓冲时，`startframe()` 让下一帧完整重建。
`framechanged()` 对照脏行、光标、模式、选区和覆盖层，略过无像素变化的绘制请求。

持续会话结束后继续保持窗口、等待 6.5 秒，再用虚拟键盘输入 `z`：

| 指标 | 基线 | P1+P2 |
|---|---:|---:|
| 活跃时 shm RSS | 8664 KiB | 8664 KiB |
| 空闲后 shm RSS | 8664 KiB | **0** |
| 空闲后进程 RSS | 36744 KiB | **28012 KiB** |
| 接着 2 秒空闲的主线程 CPU | 0 ns | 0 ns |
| 再输入后 shm RSS | 8664 KiB | 8664 KiB |

基线/优化版的活跃截图相同；各自的活跃/释放后截图也逐像素相同。
输入恢复后能继续渲染。先前的真实协议对照也验证了仅移动指针/释放按键不再产生空 commit。
释放缓冲由合成器的 release 时机约束，合成器仍持有的块会保留。

### 5.2 P2：滚动像素，只重画新行和覆盖层

`patch/reflow.c:tscrolldirt()` 随行平移脏标记，并记录区域滚动。
`wl.c:scrollpixels()` 在帧首移动 shm 像素，对新行、旧光标、选区、URL 下划线、
IME、拖尾和 SIXEL 覆盖区补画。多个互相覆盖的滚动按原顺序执行；过多记录、
没有可靠旧缓冲或 keyboard select 模式时保守重画。
每个 ShmBuffer 仍独立累计 damage，复制或像素滚动都不会提前清掉待上报区域。

同一份 `bat` 真彩色 `wl.c` 字节流，三个重复：前三场每次 180 个 60 Hz 更新，
打字场每次 90 个 30 Hz 更新。表中 draw 是各重复全部已画帧的加权平均，
CPU 是每个重复的 st 主线程 `/proc/PID/schedstat` 增量，不含子进程。

| 场景 | 基线 draw | P1+P2 draw | 基线重画行/帧 | P1+P2 行/帧 | 基线 CPU/次 | P1+P2 CPU/次 |
|---|---:|---:|---:|---:|---:|---:|
| 整屏代码刷新 | 1.710 ms | 1.721 ms | 55.82 | 56.09 | 400.70 ms | 398.17 ms |
| 主屏逐行滚动 | 1.760 ms | **0.868 ms** | 56.00 | **2.96** | 355.72 ms | **194.33 ms** |
| 备用屏区域滚动 | 1.673 ms | **0.707 ms** | 55.70 | **2.00** | 325.31 ms | **154.99 ms** |
| 逐字输入 | 0.216 ms | 0.216 ms | 2.00 | 2.00 | 66.66 ms | 67.52 ms |

滚动 draw 分别减少 **50.7% / 57.8%**，CPU 减少 **45.4% / 52.4%**。
整屏刷新与逐字输入在这次对照中基本持平，未观察到收益。

`tools/render_state_test.sh` 的随机滚动每种构建执行 6000 步，每帧与强制整屏重画
逐像素比较，并检查所有改变的像素均在上报 damage 内。五种构建包括无连字、
无宽字优化、最小功能和 REFLOW 关闭；无连字构建现在也输入宽字符，并修正旧光标
覆盖在宽字尾部时的恢复范围。真实 SIXEL 解析生成的透明/不透明图片覆盖主/备用屏、
历史浏览、滚动区域和文字覆盖；cursor trail 测试同时检查尾迹恢复。

### 5.3 P3：无损历史行尾压缩

`thiststore()` 保存整行前缀以及重复尾部 cell 的一份副本，按完整 `Glyph` 比较，
保留字符、宽字/换行标记、前景/背景、下划线颜色和 SIXEL 等属性。
`TLINE` / `TLINEABS` 经 `thistline()` 展开为可读写的完整行；屏幕行一直保持完整宽度。
独立记录历史行逻辑列数，避免 reflow 和备用屏尺寸变化时按错误的宽度展开。

事件循环结束后，`thistcompact()` 重新收紧离开视口的已展开行；正在显示的历史行和
keyboard select 两个持久光标引用的行保持地址稳定。历史元数据增加约 16 KiB。
满行内容没有重复尾部时不节省该行；不能把短日志的比例套到满宽文本上。

压缩时重新分配紧凑副本再释放原大行。实测发现原地 `realloc` 缩小虽然减少 requested
bytes，但会在大量原始页面各留下小前缀，两次 resize 后 RSS 反而超过未压缩版本；
改为单独分配副本后，resize 的收益恢复。真实搜索又验证了另一种情况：
可见行/键盘光标把 heap 末端留住，内部已释放的页面还会常驻 RSS。因此一次压缩
归还至少 1 MiB cell 时再调用 `malloc_trim(0)`，普通滚动不触发它。
修正后的搜索、持续交互与十轮 resize 对照都能保持内存收益。

`tools/history_test.sh` 对比完整历史和压缩历史：3500 步解析/滚动/选区/resize/
换屏操作，以及独立的 SIXEL reflow、键盘搜索、持久光标指针和整段历史读取测试。
文字、属性、选区文本和图片状态摘要一致；同一负载也与 P3 之前的代码独立对照一致。
2000 行短日志的历史 requested allocation 从 **8.36 MB 降至约 0.9 MB**（约 −89%）。
读取全部历史后再压缩，检查分配量回到读取前，防止浏览/搜索永久展开历史。

真实交互用 P1+P2 与 P1+P2+P3 对照：以 333 行/秒输出 2300 行短日志，
虚拟键盘连续 `Ctrl+b` 翻历史、`Ctrl+Shift+b` 搜索、输入关键词、`n`、Escape，
把输出从 1920×1200 改为 1600×1000 再改回，用键盘输入 `xyz`，再以 60 Hz 输出
100 行，最后保持窗口空闲 6 秒。每个状态都截图并采集 `/proc/PID/smaps_rollup`。

| 同一会话阶段 | P1+P2 RSS | 加入 P3 后 RSS |
|---|---:|---:|
| 历史已填满 | 40.12 MiB | **32.97 MiB** |
| 搜索结果 | 40.68 MiB | **33.75 MiB** |
| 缩小再恢复 | 40.46 MiB | **34.63 MiB** |
| 再输入/输出后 | 40.79 MiB | **34.82 MiB** |
| 最后空闲 | 32.33 MiB | **26.36 MiB** |

每次操作后等待 300 ms，尺寸切换等待 700 ms，再抓取同视角画面；
九个对应阶段的前后截图逐像素相同。输入回执严格为 `xyz`，搜索词/Return/Escape
均由 st 消费，未泄漏给子进程，并检查了搜索高亮和退出后的画面。
搜索操作的主线程 CPU 这轮为 10.79 → 20.38 ms；历史展开、重压缩与页面归还有代价。
另在未搜索的会话做十轮缩小/恢复，恢复到大窗口后的 RSS 为 34.84～35.48 MiB，后八轮波动约
0.21 MiB，没有随每轮持续增长。保留少量 allocator/cache 内存，因此 RSS 节省小于
requested allocation 的下降，未用后者代替实际进程内存。


P3 的最后一轮持续负载单独重复两次，P1+P2 与加入 P3 的同条件对照如下：

| 场景 | P1+P2 draw | 加入 P3 draw | P1+P2 CPU/次 | 加入 P3 CPU/次 |
|---|---:|---:|---:|---:|
| 主屏逐行滚动（180 次/3 秒） | 0.867 ms | 0.904 ms | 194.44 ms | 203.34 ms |
| 逐字输入（90 次/3 秒） | 0.216 ms | 0.218 ms | 66.69 ms | 69.98 ms |

新增历史复制/分配有代价：这轮滚动主线程 CPU 增加 4.6%，输入增加 4.9%，绝对量分别
约 3.0 / 1.1 ms CPU 每秒。输入的绘制时间基本持平。P3 主要换取内存，不能宣称它让
所有渲染场景都更快；P2 的滚动收益仍保留。没有读过历史时，压缩收尾直接返回，
普通输入不再无条件扫描 2000 个历史槽。

### 5.4 验证方法与产物

代码回归可直接运行：

```sh
sh tools/render_state_test.sh
sh tools/history_test.sh
sh tools/cursortrail_test.sh
CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' \
LDFLAGS='-fsanitize=address,undefined' sh tools/render_state_test.sh
CFLAGS='-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer' \
LDFLAGS='-fsanitize=address,undefined' sh tools/history_test.sh
```

本机这次测量的原始 CSV、JSON、输入字节流、驱动脚本与同视角 PNG 保留在
`~/.cache/st-analysis/`，未把插桩加入正式源码。主要产物：

- `out-base/` / `out-p2/`：P1+P2 前后每帧耗时、进程 CPU、空闲内存与截图；
- `interactive-accepted-p2/` / `interactive-accepted-p3/`：P3 修正后九个交互状态的截图、RSS/PSS、输入回执；
- `interactive-resize-p3/resize-samples.json`：十轮尺寸切换后的内存；
- `quick-p2/` / `quick-p3/`：最终持续滚动与输入的额外两次对照；
- `workload.py`、`interactive.py`、`interactive-accepted-run.py`、
  `interactive-resize-run.py`、`quick-workload.py`、`quick-run.py`：对应负载与键盘/合成器驱动。

这些结果覆盖私有 headless mango 的真实 Wayland 缓冲、输入、滚动和 resize；
实际桌面高刷新率、多窗口遮挡及不同合成器的收益仍需在对应环境测量。
当时构建、回归与 render-state/history 的 ASan+UBSan 均通过；当前入口见 README.md。
