# Wayland 后端

当前只有 `wl.c` 后端；历史 `x.c` 已删除。终端模型与解析在 `st.c`，
`win.h` 保留原 `x*` 接口名以兼容补丁，不表示仍调用 X11。

## 渲染与字体

- `patch/fcft.c`：Fontconfig/fcft 字体匹配、光栅化与回退；FONT2 按配置顺序添加备用字体。
- `patch/textrun.c`：完整词串 shaping 和有界缓存，不以丢弃连字换取性能。
- `patch/vec.c`：FreeType Outline/Stroker 矢量覆盖，pixman 合成；重复形状缓存覆盖蒙版。
- `ShmBuffer`：直接绘制 `wl_shm`。合成器持有的 buffer 不可改写，各 buffer 独立累计 damage，
  复制不清区域，成功提交后才清除。缩放按各 buffer 的实际尺寸裁剪。
- 行快照、脏列与像素滚动减少局部更新；未知变化、覆盖层或不可靠旧缓冲保守整行重画。
- 逻辑尺寸与 buffer 像素分开；fractional-scale + viewporter 支持分数缩放，字体随 scale/zoom 重载。

没有可切换的 Cairo 路径。字体回退、抗锯齿和部分 emoji 外观与旧后端不同，
详见 [迁移记录](PIXMAN-FCFT-MIGRATION.md)，不声称逐像素等价。

## 输入、选区与窗口

- xkbcommon 解析键盘，按合成器提供的 repeat rate/delay 重复按键；本地快捷键优先。
- Kitty 键盘协议支持 flags 1/2/8，未实现 4/16；主/备用屏维护独立协议状态。
- `wl_pointer` 滚轮归一化为已有鼠标动作；cursor-shape 不可用时回退 cursor theme。
- 剪贴板用 `wl_data_device`，主选区用 primary-selection；异步管道接入事件循环。
  不可变快照让正在发送的旧选区不受替换影响，EPIPE/SIGPIPE 不终止 st。
- 输入法使用 text-input-v3；preedit 自绘，commit 写入 PTY，候选框位置由光标矩形提供。
- xdg-shell 管理窗口，xdg-decoration 协商装饰。图标由 desktop entry/app_id 解析，
  不是 `_NET_WM_ICON`，也不提交 xdg-toplevel-icon 图片。

协议由 Makefile 生成到 `protocols/`。tablet-v2 虽没有直接输入处理，
仍是 cursor-shape 生成代码的链接依赖，不可单独删掉。
缺少非核心扩展会回退或禁用对应功能，不保证所有合成器支持输入法、主选区和分数缩放。

## 行为与配置

- 启用 ALPHA 时，实际全屏背景自动不透明；退出后恢复配置值，不改写 alpha 或 OSC 配色。
  最大化不等于全屏，也不要求启用 FULLSCREEN_PATCH。
- Cursor trail 的时间、衰减、距离和透明度由 `config.h` 的 `cursortrail*` 控制。
  运动几何与本地 Kitty 参考比对；触发门控不等价于 Kitty 的同名时间参数。
- 停止绘制 5 秒后回收可释放 SHM；较大的 text-run 缓存空闲 30 秒后收紧到最近使用的 1 MiB。
- 合成器不回帧回调时备用绘制逐步退避至最多 2 秒；PTY 读取/解析继续，
  callback、configure 与交互恢复正常节奏。失焦不代表不可见。
- reflow 直接读取紧凑历史；resize 后 500 ms 合并回收，持续缩放最多等待 2 秒。
  普通字体启动时加载，其他样式首次实际绘制时加载，存在首次使用成本。

`-c` 设置 app_id，`-n` 在没有 `-c` 时提供 app_id；`-g` 的行列尺寸是初始请求，
最终尺寸由合成器决定。位置偏移、`-i`、`-w` 仅保留旧 CLI 兼容，没有 X11 定位/嵌入效果。
`WINDOWID` 不提供 X11 窗口 ID；依赖它的外部命令需使用 Wayland 对应工具。

## 排查

先 `make`，用 `./st` 验证工作区版本；构建不自动安装或替换已运行进程。
`WAYLAND_DEBUG=1 ./st` 可诊断协议，但不要在正式性能测量时启用。
字体/键位以本地配置为准；快速尺寸往返残缺见 [btm 分析](BTM-RESIZE-ANALYSIS.md)。
回归入口见 [README.md](README.md)，实测与限制见 [OPTIMIZATIONS.md](OPTIMIZATIONS.md)。
