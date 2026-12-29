# 来源与致谢 / Notices

MCU2-CarPlay 以 GNU GPL v3.0 发布，见 [LICENSE](LICENSE)。

| 项目 | 许可证 | 本仓库中的使用 |
|---|---|---|
| [DashPlay](https://github.com/yizhixiaoheigou/DashPlay) | GPL-3.0 | `src/usb/ncm_codec.[ch]` 来自 DashPlay 的一个衍生版本；无线会话内的 iAP2 隧道参考其实现 |
| [PlayPort](https://github.com/youcci/playport)、[DiPlay](https://github.com/shihabal3amri/DiPlay)、[xcertplay](https://github.com/shilapi/xcertplay)、[WheelPlay](https://github.com/fython/wheelplay) | GPL-3.0 | AirPlay、HAP、iAP2、Lockdown 协议实现的参考，DashPlay 也建立在它们之上 |
| [lwIP](https://savannah.nongnu.org/projects/lwip/) 2.2.0 | BSD-3-Clause | `third_party/lwip/`，只保留编译所需的文件，内容未修改，许可证见其 `COPYING` |
| [webrtc-audio-processing](https://gitlab.freedesktop.org/pulseaudio/webrtc-audio-processing) 2.1（WebRTC） | BSD-3-Clause | 通话回声消除，静态链接进 `carplayd`；源码不在仓库里，由 `third_party/build-webrtc-apm.sh` 下载编译 |
| [Abseil](https://abseil.io/) 20240722 | Apache-2.0 | 上一项的依赖，静态链接 |

运行时动态链接的系统库（FFmpeg、OpenSSL、Opus、ALSA、libva、FreeType、Mesa、X11 等）不包含在本仓库中，各自适用其许可证。
车机自带的 `libbsa.so` 和原厂配置文件也不包含在内，程序只在车上运行时使用。

本仓库不包含任何 MFi 证书或私钥。

CarPlay、iPhone、AirPlay、MFi 是 Apple Inc. 的商标，Tesla 是 Tesla, Inc. 的商标。本项目与 Apple、Tesla 及上述项目均无从属或背书关系。
