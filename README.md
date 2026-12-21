# st-wayland

基于 [st-flexipatch](https://github.com/bakkeby/st-flexipatch) 的原生 Wayland 终端。
文本使用 fcft，矢量使用 FreeType，pixman 直接合成到 `wl_shm`；不需要 Cairo、X11/Xft 或 xcb。
图像支持 Kitty Graphics，另有 Kitty 键盘协议与多光标补丁；开关以 `patches.h` 为准。

## 构建与运行

依赖：C 编译器、make、pkg-config、wayland-scanner、wayland-protocols、
Wayland client/cursor、xkbcommon、Fontconfig、FreeType、pixman、fcft。
开启 `LIGATURES_PATCH` 时，fcft 必须支持 text-run shaping；Kitty Graphics 另需 zlib、libpng。

```sh
make -j2
# 未安装时先安装 terminfo，再运行工作区二进制：
tic -sx st.info
./st
# 可选，默认安装到 /usr/local：
sudo make install
```

- `config.h`：字体、配色、键位和行为；首次构建从 `config.def.h` 复制。
- `patches.h`：编译期补丁开关；首次构建从 `patches.def.h` 复制。
- `config.mk`：编译参数、依赖与安装目录。更改补丁开关后用 `make clean && make`。
- `st.desktop` 的 `Icon=st` 提供窗口图标，合成器按 app_id 查找；无 NETWMICON 解码依赖。

可选补丁源码保留，不把当前关闭的补丁当作死代码。上游依赖 X11 的补丁不保证能在本后端启用。
命令行选项见 `st.1`，实际快捷键以 `config.h` 为准。

## 验证

```sh
# 隔离构建的回归测试；render_test.sh 是交互显示样例，不在此循环内。
for test in tools/*_test.sh; do
    [ "$test" = tools/render_test.sh ] || sh "$test" || exit
done
python3 -B tools/bench_test.py
```

多数测试不连接桌面；`selection_sigpipe_test.sh` 使用独立 headless mangowm，
缺少合成器或所需协议时会跳过。Cursor trail 的 Kitty 源码对照缺少参考源码时也会跳过。
Sanitizer 用法和测量边界见 [OPTIMIZATIONS.md](OPTIMIZATIONS.md)。

## 文档

- [WAYLAND.md](WAYLAND.md)：后端、配置和兼容边界。
- [FAQ](FAQ)：终端识别、字体和输入问题。
- [OPTIMIZATIONS.md](OPTIMIZATIONS.md)：当前优化与历轮实测，包含未改善和退步项。
- [MEMORY-RENDER-ANALYSIS.md](MEMORY-RENDER-ANALYSIS.md)：SHM、像素滚动、历史压缩对照。
- [PIXMAN-FCFT-MIGRATION.md](PIXMAN-FCFT-MIGRATION.md)：最终渲染迁移与外观/性能差异。
- [FOOT-ST-PERFORMANCE.md](FOOT-ST-PERFORMANCE.md)：优化前的 foot 对照，不代表当前版本排名。
- [BTM-RESIZE-ANALYSIS.md](BTM-RESIZE-ANALYSIS.md)：快速尺寸往返的应用缓存问题。
- [tools/bench.md](tools/bench.md)：负载工具及其测量限制。

作者与许可见 [LICENSE](LICENSE)。
