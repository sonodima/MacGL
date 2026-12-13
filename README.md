<div align="center">
  <img src=".github/logo.png" width="160"/>
  <h1>MacGL</h1>
  <img src="https://img.shields.io/badge/mac%20os%20x-10.6%20to%2010.13-lightgrey.svg?style=for-the-badge&logo=apple"/>
</div>

<br>

> GPU-accelerated OpenGL for Mac OS X 10.6 to 10.13 running under QEMU.
>
> Includes a display driver and a custom OpenGL engine built on top of Mesa's virgl driver, passing GPU calls to the host via virtio-gpu and virglrenderer.

![Blender and CINEBENCH on 10.6, running together with Apple Maps on 10.13](.github/demo.png)

## Overview

Without proper graphics acceleration, macOS falls back to slow CPU rendering in QEMU. Apps requiring hardware OpenGL crash on launch, everything else stutters, and Quartz Extreme is disabled.

MacGL brings back hardware-accelerated OpenGL, restoring smooth UI rendering, Mission Control, Core Animation, and Core Image.

## Installation

Make sure your host runs QEMU with `virtio-vga-gl` and virglrenderer enabled.

Download `MacGL.pkg` from the [releases page](https://github.com/sonodima/MacGL/releases), run it inside the guest, and reboot. The same installer works across all supported OS versions.

Because the kext is unsigned, you'll need a few workarounds depending on your macOS version:

- **10.10:** Add `kext-dev-mode=1` to your boot-args.
- **10.11+:** Partially disable SIP to allow unsigned kexts, `/System` modifications, and `task_for_pid` _(set `csr-active-config` to `0x7`, or simply run `csrutil disable`)_.
- **10.12 – 10.13:** Apple restricts system processes to loading only Apple-signed libraries. The installer disables library validation system-wide to work around this. The uninstaller reverts this change.

## Uninstallation

Double-click `/Library/Application Support/MacGL/Uninstall MacGL.command`, enter your password, and reboot.

## Building

You will need Xcode, [mise](https://mise.jdx.dev), and `Xcode_4.2_4C199.dmg` _(available on developer.apple.com)_ to provide the 10.6 SDK.

```sh
mise install
mise run sdk path/to/Xcode_4.2_4C199.dmg
mise run build    # build/MacGL.pkg
```

To publish a release, push the commit to release, then run `mise run release 0.2.0` _(needs [gh](https://cli.github.com))_. Other builds are version 0.0.0.

## Limitations

Aux buffers (`kCGLPFAAuxBuffers`, `APPLE_aux_depth_stencil`) are not supported, since Mesa 21.3 no longer has them.
