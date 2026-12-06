# CableScreen

CableScreen streams a desktop to a browser over a local network. The host is a native C++ desktop application with a GTK 4 interface. The browser viewer is served by the host and opens without installing a viewer app.

![CableScreen desktop app streaming to a browser on loopback](docs/cablescreen-desktop.jpg)

## Download and run

Download the x64 or ARM64 archive for your host from [GitHub Releases](https://github.com/jmazyar/cable-screen/releases). For builds between releases, open a successful **Build CableScreen** run under **Actions** and download its artifact.

| Host | How to run |
| --- | --- |
| Windows 10/11 x64 or Windows 11 ARM64 | Extract the ZIP and open **CableScreen.exe**. Move the entire folder together with its DLLs. Use **CableScreenHost.exe** for terminal commands and scripts. |
| macOS 15 or newer | Extract the ZIP and open **CableScreen.app**. The build is ad hoc signed. Grant Screen & System Audio Recording access when macOS prompts. |
| Linux | Extract the tarball and run **CableScreen**. The build targets Ubuntu 24.04 or compatible systems. It uses the system GTK, X11, PipeWire, and portal libraries. |

On Ubuntu 24.04, install the runtime libraries if they are missing.

```sh
sudo apt install libgtk-4-1 libsoup-3.0-0 libjpeg-turbo8 libx11-6 libxrandr2 libportal1 \
  libgstreamer1.0-0 libgstreamer-plugins-base1.0-0 gstreamer1.0-plugins-base
```

On Wayland, also install `gstreamer1.0-pipewire` and use a running PipeWire service and your compositor's XDG Desktop Portal ScreenCast backend. The system picker selects the display.

## Start a stream

1. Connect the host and viewer to the same trusted network. Direct Ethernet or a supported Thunderbolt networking link also works.
2. Select the host network adapter and enter the viewer device's IPv4 address. For a test on the host itself, select **Loopback** and leave the viewer address blank.
3. Choose **Mirror** or **Existing display** and click **Start**. On Wayland, choose a display in the system picker.
4. Copy the viewer URL into a browser on the viewer device. Select **Fullscreen** to fill the display.

For a direct Thunderbolt or Ethernet connection, select the cable adapter and click **Refresh** with the viewer address field blank. CableScreen suggests an IPv4 address when the host has seen exactly one matching neighbor on that adapter. Verify the suggestion on the viewer device before starting. If the cache is empty, ping the host adapter’s IPv4 address from the viewer and try **Refresh** again, or enter the viewer address manually.

The stream preserves the display's aspect ratio and defaults to a maximum size of 2560×1600. If the viewer cannot connect, check that the host firewall allows TCP port 8765 on the chosen adapter from the viewer address. The stream and remote input use unencrypted HTTP, so use a trusted network.

On Windows, **Windows audio** streams the default playback device. Click **Enable audio** in the browser. Enable **Allow remote keyboard and mouse** on the host and click **Control Windows** in the browser to send input. Audio and remote input are currently Windows features.

## Windows virtual display driver

For an extended desktop, use an existing secondary display or install the optional signed CableScreen driver. The driver requires Windows 11 and is built separately from the desktop app. The [driver project](driver/CableScreenVirtualDisplay.vcxproj) is based on Microsoft's IddCx sample. The [Microsoft Public License](driver/LICENSE) applies to the driver source derived from that sample.

Build the driver from Visual Studio Developer PowerShell with Desktop development with C++ and a matching Windows SDK and WDK.

```powershell
powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\driver\Build-Driver.ps1 -Platform x64
```

Use `-Platform ARM64` for ARM64. Submit the output for [Windows driver signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/driver-signing). In CableScreen, click **Install virtual display driver** and choose the signed package's `CableScreenVirtualDisplay.inf`. Use **Extend with CableScreen driver** for a virtual display. Stopping the stream closes the software device and leaves the driver staged. Use **Remove driver** to uninstall it.

## Build from source

Use CMake, a C++20 compiler, GTK 4, libsoup 3, libjpeg, pkg-config, and `glib-compile-resources`. On Windows, use an MSYS2 CLANG64 or CLANGARM64 shell and install JSON-GLib. On macOS, install GTK 4, libsoup, and jpeg-turbo through Homebrew. On Ubuntu, install the development dependencies below.

```sh
sudo apt install build-essential cmake pkg-config libgtk-4-dev libsoup-3.0-dev libjpeg-dev \
  libx11-dev libxrandr-dev libportal-dev libgstreamer-plugins-base1.0-dev
```

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
cmake --install build --prefix dist/CableScreen
```

The [GitHub Actions workflow](.github/workflows/desktop-build.yml) packages artifacts on pushes, pull requests, and manual runs. The browser viewer is embedded in the executable.

## Publish a release

Commit the changes you want to ship on `main`. Set the version in [CMakeLists.txt](CMakeLists.txt) to match the release tag so the app reports the same version. Replace `v1.2.3` below with an unused version tag.

```sh
git switch main
git push origin main
git tag -a v1.2.3 -m "CableScreen 1.2.3"
git push origin v1.2.3
```

Track the **Build CableScreen** run under [Actions](https://github.com/jmazyar/cable-screen/actions). After all six builds pass, GitHub publishes the Windows, macOS, and Linux archives for x64 and ARM64 under **Assets** on the [Releases page](https://github.com/jmazyar/cable-screen/releases). GitHub also lists its source archives there.

To rebuild an existing release, open **Actions → Build CableScreen → Run workflow**, select `main`, and enter the existing tag in **release_tag**. The workflow builds that tag and attaches any missing archives.

## Command line

Passing options starts the host without its GTK window. On Windows, run `CableScreenHost.exe` from the extracted folder. On macOS, use `CableScreen.app/Contents/MacOS/CableScreen` as the executable.

```sh
./CableScreen --help
./CableScreen --list-monitors
./CableScreen --mirror --bind 192.0.2.10 --viewer-ip 192.0.2.20
./CableScreen --extended --monitor 2
```

The example addresses are placeholders. On Wayland, use the system picker instead of `--monitor` or `--extended`.
