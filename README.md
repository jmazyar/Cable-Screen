# CableScreen

CableScreen shares a desktop over a local network. Run the Rust and Slint desktop app as a **Host** or a **Viewer**, or open the host URL in a browser.

![CableScreen running in Host mode with the Viewer tab available](docs/cablescreen-desktop.jpg)

## Download and run

Download the Windows x64 or ARM64 archive from [GitHub Releases](https://github.com/jmazyar/cable-screen/releases). Unpack the whole archive before running the app. Development builds for Windows, macOS, and Linux are available as artifacts from the [Build CableScreen workflow](https://github.com/jmazyar/cable-screen/actions/workflows/desktop-build.yml).

| System | Open after unpacking |
| --- | --- |
| Windows 10/11 x64 or Windows 11 ARM64 | **CableScreen.exe**. Use **CableScreenHost.exe** for terminal commands and scripts. |
| macOS 15 or newer | **CableScreen.app**. The build is ad hoc signed. Grant Screen & System Audio Recording access when prompted. |
| Linux | **CableScreen**. The archive targets Ubuntu 24.04 or compatible systems and uses the system display and GStreamer libraries. |

On Ubuntu 24.04, install missing runtime libraries with:

```sh
sudo apt install libfontconfig1 libxkbcommon0 libxkbcommon-x11-0 libgstreamer1.0-0 libgstreamer-plugins-base1.0-0
```

Wayland capture additionally needs PipeWire, `gstreamer1.0-pipewire`, `gstreamer1.0-plugins-base`, and an XDG Desktop Portal ScreenCast backend for your compositor.

## Share a display

1. Connect the host and viewer to the same trusted Wi‑Fi network, Ethernet network, or direct Thunderbolt networking link. Check that the network allows devices to reach each other.
2. On the host, select **Host**, choose the adapter for that connection, and enter the viewer device’s IPv4 address. For a test on the host itself, choose **Loopback** and leave the viewer address blank.
3. Choose **Mirror primary display**, **Existing extended display**, or **Virtual Extend** on Windows. The Wayland system picker lets you choose a display when streaming starts.
4. Click **Start**, then **Copy URL**. Open the URL in a browser, or enter it in CableScreen’s **Viewer** tab on the receiving device and click **Connect**.

For a direct Thunderbolt or Ethernet connection, select the cable adapter and click **Refresh adapters and displays** with the viewer address blank. The app suggests an IPv4 address when the host has seen exactly one matching device on that adapter. When several devices are found, select one from **Discovered viewers** or type its address. Verify the address before starting. If the adapter shows **no IPv4 address**, configure IPv4 on the direct connection and refresh again. If the cache is empty, ping the host adapter’s IPv4 address from the viewer and try again, or enter the viewer address manually.

### Test over Wi‑Fi

On the host, choose the Wi‑Fi adapter and allow inbound TCP port 8765 from the viewer’s IP in the host firewall. On a second device on the same Wi‑Fi network, open the URL in a browser, then try it in the desktop Viewer. Move something on the shared display and confirm that the picture updates. If both clients time out, check the selected adapter, viewer IP, firewall, and router client isolation.

The desktop Viewer supports video and fullscreen. On Windows hosts, the browser viewer also supports playback audio and optional mouse and keyboard control. Streaming uses HTTP, so only share over a trusted network.

### Window and tray

The Host window can grow wider. Its height is capped at the controls, with scrolling available when you make it shorter. The Viewer window can resize freely and enter fullscreen.

Choose **Minimize to tray** to hide the window while streaming continues. Use **Show CableScreen** or **Quit** from the tray menu. Closing the window also hides it when the tray is available. Linux desktops without a StatusNotifier tray use ordinary window minimization.

## Windows virtual display driver

For a direct Thunderbolt or USB4 connection, select the Windows adapter. If it has no IPv4 address and the Mac has a self-assigned `169.254.x.x` address, click **Set Windows IPv4** and approve the administrator prompt. CableScreen adds a temporary link-local address and refreshes the adapter list. If the Mac does not appear in viewer discovery, enter its Thunderbolt IPv4 address in **Viewer IPv4**.

Use **Existing extended display** for a physical secondary monitor. **Virtual Extend** creates a temporary software monitor on Windows 11 and requires a signed CableScreen driver package for the host’s architecture.

Click **Install driver** to use the signed INF, CAT, and DLL bundled in `driver/x64` or `driver/arm64` next to the executable. If your build has no bundled package, use **Choose signed INF** and select `CableScreenVirtualDisplay.inf` from a signed package for your Windows architecture. Approve Windows’ administrator prompt. Then choose **Virtual Extend** and start the stream. Windows prompts to elevate the helper that owns the virtual monitor. Stopping the stream removes the temporary monitor and leaves the driver installed.

To uninstall, stop the stream, click **Remove driver**, then **Confirm removal**, and approve Windows’ prompt. CableScreen removes its own driver package.

The [driver project](driver/CableScreenVirtualDisplay.vcxproj) is built separately using Visual Studio, the Windows SDK, and the WDK. The [Microsoft Public License](driver/LICENSE) applies to driver source derived from Microsoft’s IddCx sample.

```powershell
powershell.exe -NoProfile -File .\driver\Build-Driver.ps1 -Platform x64
```

Use `-Platform ARM64` for ARM64 and submit the package for [Windows driver signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/driver-signing). The Actions build packages signed files when supplied in `driver/signed/x64` or `driver/signed/arm64`.

## Build from source

Use a current stable Rust toolchain. On Linux, install the build dependencies:

```sh
sudo apt install build-essential pkg-config libfontconfig1-dev libxkbcommon-dev libgstreamer-plugins-base1.0-dev
```

```sh
cargo build --locked --release
cargo test --locked
cargo run --locked --bin CableScreen
```

## Publish a release

Commit the changes to ship on `main` and set the version in [Cargo.toml](Cargo.toml). Replace `v1.2.3` below with an unused version tag.

```sh
git switch main
git push origin main
git tag -a v1.2.3 -m "CableScreen 1.2.3"
git push origin v1.2.3
```

Track the build under [Actions](https://github.com/jmazyar/cable-screen/actions). When the Windows builds pass, the workflow attaches the Windows x64 and ARM64 archives to the [release](https://github.com/jmazyar/cable-screen/releases). To fill in missing assets for an existing Rust release, run **Build CableScreen** from `main` with that tag in **release_tag**.

## Command line

Run `CableScreenHost.exe` on Windows, `CableScreenHost` on Linux, or `CableScreen.app/Contents/MacOS/CableScreenHost` on macOS.

```sh
./CableScreenHost --help
./CableScreenHost --list-monitors
./CableScreenHost --mirror --bind 192.0.2.10 --viewer-ip 192.0.2.20
./CableScreenHost --extended --monitor 2
```

Use the address and display number for your own host. On Wayland use the system picker instead of `--monitor` or `--extended`.
