# wddm-mali

A Windows (WDDM) driver for the Arm Mali-G52 GPU in the Rockchip RK3576,
and the Mali-G52 2EE in the RK3566 (JLCLab (LCKFB) TaishanPi 1M).
The user-mode half is Mesa's Panfrost under Mesa's D3D10 frontend, with
[our patches](mesa-patches/). The kernel-mode half, `maliwddm`, is new and
owns the display as well on the RK3576. Windows on these boards
([woa-rockchip](https://github.com/gahingwoo/woa-rockchip)) otherwise draws its
desktop on the CPU.

![FurMark through the OpenGL driver, the WDDM adapter's properties, and dxdiag](docs/imgs/tspi3m-2026-11-24-furmark-adapter.webp)

## Status

Tested on the JLCLab (LCKFB) TaishanPi 3M (and since 2026-11-26 the Radxa ROCK 4D, 12 GB) under Windows 11 23H2; the early
milestones ran on the ArmSoM CM5-IO. Switches and defaults:
[docs/SETTINGS.md](docs/SETTINGS.md).

| Feature | Status | Doc |
|---|---|---|
| Desktop composed on the GPU (DWM), VOP2 scan-out | board-tested | [PERF.md](docs/PERF.md) |
| WDDM 2.0 (falls back to 1.3 on a failed boot) | board-tested | [WDDM2.md](docs/WDDM2.md) |
| Direct3D feature level 10_1 | board-tested | [D3D11-UMD.md](docs/D3D11-UMD.md) |
| OpenGL 3.1 | board-tested | |
| ARM64, x64 and x86 programs | board-tested | |
| HDMI hot-plug, EDID modes and refresh rates, HDMI audio | board-tested | [HDMI-HPD.md](docs/HDMI-HPD.md), [DISPLAY-MODES.md](docs/DISPLAY-MODES.md) |
| Smaller modes scaled by the VOP2 | board-tested | [DISPLAY-MODES.md](docs/DISPLAY-MODES.md) |
| Panel and HDMI as an extended desktop (`HdmiExtend`) | off by default | [DUAL-DISPLAY.md](docs/DUAL-DISPLAY.md) |
| 702 MHz GPU clock on a 775 mV rail, thermal guard | board-tested | [PERF.md](docs/PERF.md) |
| GPU temperature and counters in Task Manager | board-tested | [PERFDATA.md](docs/PERFDATA.md) |
| Edge and Chrome page rendering on the GPU, Direct3D 11 windows (blt and flip model) | board-tested | [EDGE-PRESENT.md](docs/EDGE-PRESENT.md) |
| Video decode, H.264, HEVC, VP9, AV1, zero copy (`UmdVideo`), in Edge, Chrome and mpv | board-tested, on by default | [VIDEO-DECODE.md](docs/VIDEO-DECODE.md), [CHROMIUM-VIDEO.md](docs/CHROMIUM-VIDEO.md) |
| Feature level 11_0 for Chromium's video decoder (`UmdReportFL11`) | board-tested, on by default | [CHROMIUM-VIDEO.md](docs/CHROMIUM-VIDEO.md) |
| OpenCL (rusticl) | board-tested | [OPENCL.md](docs/OPENCL.md) |
| Vulkan 1.0 (panvk, not conformant, opt-in) | board-tested, windows at about 6 frames a second | [VULKAN.md](docs/VULKAN.md) |
| DisplayPort over USB-C as a second display (`UsbcDp`) | off by default, not board-tested | [USBC-DP.md](docs/USBC-DP.md) |
| RK3566 (TaishanPi 1M, `RKCP6402`): rendering on the Mali-G52 2EE, desktop copied into the firmware framebuffer | board-tested (Windows 11 22631) | [RK3566.md](docs/RK3566.md) |

Known limit: a heavy program makes the whole desktop wait.
All docs: [docs/](docs/README.md).

![Task Manager on the TaishanPi 1M: Rockchip RK3566 Mali-G52 2EE (WDDM), DirectX 11, feature level 10.1](docs/imgs/tspi1m-2026-12-12-taskmgr-gpu.png)

## Milestones

2026-11-27: Microsoft Edge hardware accelerated on the Mali-G52 (WDDM 2.0), TaishanPi 3M

![edge://gpu on the TaishanPi 3M: compositing, WebGL and video decode hardware accelerated, ANGLE on the Mali-G52](docs/imgs/tspi3m-2026-11-27-edge-gpu.webp)

![Edge rendering a page on the Mali-G52 at 2560x1440](docs/imgs/tspi3m-2026-11-27-edge-page.webp)

## Installing

Needs Windows 11 23H2 on ARM64, test signing on (Secure Boot off), and
[edk2-rk3576 0.5.0](https://github.com/gahingwoo/edk2-rk3576/releases/tag/0.5.0)
or later, which powers the GPU and describes it in ACPI as `RKCP7402`.
On the RK3566 (TaishanPi 1M, `RKCP6402`): Windows 11 23H2 or later and the
[quartz64_uefi](https://github.com/gahingwoo/quartz64_uefi/releases)
firmware v2.3-tspi1m.2 or later; see [RK3566.md](docs/RK3566.md).

The driver is in the driver package of
[woa-rockchip 0.5.0](https://github.com/gahingwoo/woa-rockchip/releases/tag/0.5.0)
(`rk3576-drivers-arm64-0.5.0.zip`, `install.cmd /online <board>`). Edge and
Chrome need no extra switch. CI's `wddm-mali-g52-driver-arm64` artifact is
the newest untested build; the steps are in
[INSTALL.txt](drivers/maliwddm/INSTALL.txt). No Visual C++ runtime is
needed: the user-mode driver has the C runtime linked in.

Everything is built in GitHub CI; there is no local Windows toolchain.

## Hardware

| | |
|---|---|
| GPU | Mali-G52 (Bifrost, job manager), `rockchip,rk3576-mali` |
| Registers | `0x27800000`, 128 KiB |
| Interrupts | job SPI 347, MMU SPI 348, GPU SPI 349 (ACPI GSIV 379, 380, 381) |
| Power | domain `PD_GPU`; supply `vdd_gpu_s0`, RK806 BUCK5, 750 mV at power-on |
| Clock | `CLK_GPU`; the driver sets it, at most 600 MHz unless `GpuClkHigh` allows 702 |

The RK3566 (Mali-G52 2EE, `0xFDE60000`, GSIV 72, 73, 71) gets its clock from
the firmware; the RK3566 column of [RK3566.md](docs/RK3566.md) has the rest.

## Acknowledgements

Thanks to [JLC](https://jlc.com/) (嘉立创) for sponsoring the JLCLab (LCKFB)
TaishanPi 3M, its MIPI DSI screen, the fan and the EC20 4G module, and to
[ArmSoM](https://www.armsom.org/) for sponsoring the CM5 module and the
CM5-IO board.

## License

GPL-2.0, see [LICENSE](LICENSE). Code taken from Mesa keeps its own
licence, mostly MIT.
