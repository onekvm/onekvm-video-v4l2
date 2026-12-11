# onekvm-video-v4l2

[English](README.md) | 简体中文

`onekvm-video-v4l2` 是 OneKVM 的独立原生 V4L2 视频后端。
它用 C 动态库替换了旧的 Go `-buildmode=plugin` 插件；OneKVM Core 通过
`onekvm_video_backend_query` 加载该库。采集使用 Linux V4L2，H.264 编码使用
libx264；如果内核提供 V4L2 M2M H.264 编码器，则会尝试使用并在不可用时回退到
x264。本仓库不包含 HID 或 USB Gadget 代码。

## 主要功能

- 从 V4L2 设备采集 NV12 或 YUV420P 画面（默认 `/dev/video0`）。
- 编码 H.264（AUTO 表示 H.264），输出 Annex-B NAL。
- 以软件编码主路 MJPEG，每包包含一张完整 JPEG。帧超过按尺寸计算的
  字节预算时降质重编，最大包长为 Tight 传输的 4 MiB 减一字节。
- 提供 1080p60、720p60 和 480p30 三档输出。
- 配置高度 `1080` / `720` / `480` 映射到上述分辨率；高度 `0` 表示沿用设备当前格式。
- 可报告采集是否在进行，并能中断阻塞读。
- 没有 V4L2 M2M H.264 编码器时回退到 libx264。

后端以单个动态库的形式部署：

```text
/usr/lib/onekvm/video-backends/v4l2.so
```

该后端的 OpenEmbedded 打包位于 `onekvm-distro`。本项目使用独立的标准 CMake
构建，编译时不依赖 `onekvm-core` 源码。

## 主机侧测试

下列测试不需要摄像头。如果没有可采集的 `/dev/video*` 节点，
`vivid-capture-test` 会打印 `SKIP` 并以 0 退出：

```sh
cmake -S . -B build \
  -DBUILD_TESTING=ON \
  -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

构建依赖：CMake 3.16+、C11 编译器、pkg-config、`libx264`
（`pkg-config --exists x264`，Debian/Ubuntu 上通常为 `libx264-dev`）以及
pthread。测试会对刚刚编出的 `v4l2.so` 做 `dlopen`，不使用安装路径。

当前生产用的 OneKVM x86 QEMU 内核关闭了 MEDIA，因此客户机里的
`make x86-acceptance` 无法验证本后端。采集测试应在启用了 media 的主机上使用
`vivid`（或真实 V4L2 采集设备）进行，而不是默认的 x86 验收客户机。

本地安装示例：

```sh
DESTDIR="$PWD/stage" cmake --install build --prefix /usr
```

安装内容包括动态库、`include/onekvm/video_backend_v1.h`、设备后端描述文件和
system-plugin 注册文件。

## OneKVM ABI

动态库只对外导出一个入口：

- `onekvm_video_backend_query`：视频采集和编码。

接口定义位于 `include/onekvm/video_backend_v1.h`。Core 会把后端报告的
`driver_id`（`v4l2`）与描述文件中的 `driver` 字段对照，并在 ABI 不兼容时拒绝
加载。绑定编码器入口保持为 `NULL`。encoder 分配和 `source_snapshot` 已实现，
因此 Recall 这类可选插件可以走与硬件后端相同的 v1 尾部 ABI。

libx264 回退直接借出连续的 Annex-B 数据。调用方须在下一次编码器调用前使用或复制。

## 许可证

本项目使用 GNU General Public License v2.0 或更高版本（因为链接了 libx264），
完整条款见 [LICENSE](LICENSE)。


## 通用 V4L2 图像转换

`include/onekvm/v4l2_transform.h` 与 `src/v4l2_transform.c` 提供独立的
V4L2 mem2mem 转换组件，可被平台后端编译复用。输入通过 OUTPUT DMABUF，
输出通过可缓存 CAPTURE MMAP，使用标准格式、裁剪和色彩属性，当前输出为
RGB565。设备路径由调用方传入；平台可提供 `/dev/onekvm-vproc` 稳定别名。
每个实例复用输入附件和输出映射，仅允许一个待完成任务／借用帧。
`receive(..., 0)` 不阻塞；调用方在完成或销毁前保留输入数据，成功后显式释放
借用帧。错误直接返回负 errno，不提供软件转换回落。
