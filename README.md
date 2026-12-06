# CableScreen

CableScreen streams a Windows desktop over a local network. The C++ host uses Slint. View the stream in a browser or in the C++ and Slint viewer for Android, Linux, and macOS.

![CableScreen host streaming a display over loopback](docs/cablescreen-desktop.jpg)

*Host screenshot from an earlier build.*

## Windows host

Download the x64 or ARM64 Windows archive from [GitHub Releases](https://github.com/jmazyar/cable-screen/releases). Unpack it and open **CableScreen.exe**. The host is packaged as one executable. Use the same executable with arguments for command-line hosting.

1. Connect the host and viewer to the same trusted Wi-Fi, Ethernet, or Thunderbolt network.
2. Select the Windows network adapter. For a test on the host itself, select **Loopback** and leave the viewer address blank.
3. Enter the viewer’s IPv4 address or select a discovered address beside the field. **Refresh adapters and displays** updates discovery.
4. Choose **Mirror**, **Existing display**, or **Extend with CableScreen driver**, then click **Start**.
5. Open the viewer URL in a browser or enter it in CableScreen Viewer.

Use **Low bandwidth** on a slower connection or **Sharp text** for documents and drawings on a fast connection. **Sharp text** preserves more color detail and uses more bandwidth. You can also lower **Maximum resolution** if playback stutters.

If discovery shows no candidates, enter the viewer’s IPv4 address directly. The viewer must be able to reach TCP port 8765 on the selected Windows adapter. Use a trusted network because the stream uses HTTP.

## Viewer

Download the `CableScreen-Viewer` artifact for your device from [GitHub Actions](https://github.com/jmazyar/cable-screen/actions/workflows/desktop-build.yml). The Android ARM64 artifact is a debug-signed APK for sideload testing. On Linux, extract the archive and run **CableScreenViewer**. On macOS, extract and open **CableScreenViewer.app**.

On Ubuntu, the Linux viewer uses the system Fontconfig and keyboard libraries. Install `libfontconfig1`, `libxkbcommon0`, and `libxkbcommon-x11-0` if they are missing.

Enter the host URL and choose **Connect**. To hear the stream, enable **Windows audio** on the host, select an output in the native viewer, and click **Play audio**. Use **Mute** before changing devices. The output list depends on what the platform exposes. **System default** follows the viewer’s system audio routing.

Enable **Allow remote keyboard and mouse** on the host and choose **Control Windows** on the viewer. The native viewer sends keys, clicks, and taps. For native Windows touch and pen events, including pressure and tilt when the device reports them, open the browser viewer and turn on **Control Windows**. The browser path supports one active touch or pen contact at a time.

## Windows virtual display

**Existing display** shares a secondary display already present in Windows. **Extend with CableScreen driver** creates a temporary virtual monitor on Windows 11 using the signed CableScreen driver.

Click **Get signed driver** to open the upstream [Virtual Display Driver releases](https://github.com/VirtualDrivers/Virtual-Display-Driver/releases). Install the signed package for your architecture and add a monitor with its controls. In CableScreen, refresh, choose **Existing display**, and select that monitor. The driver installs separately from the host executable.

If you have the signed CableScreen driver, use **Choose signed INF** and approve the Windows prompt. **Extend with CableScreen driver** creates the display for the duration of the stream. **Remove driver** uninstalls the CableScreen driver.

Build the driver from Visual Studio Developer PowerShell with Desktop development with C++ and a matching Windows SDK and WDK.

```powershell
powershell.exe -NoProfile -File .\driver\Build-Driver.ps1 -Platform x64
```

Use `-Platform ARM64` for ARM64. Submit the output for [Windows driver signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings). The [Microsoft Public License](driver/LICENSE) applies to driver source derived from Microsoft’s IddCx sample.

## Build from source

Use CMake, Git, and a C++20 compiler. If Slint 1.19 is installed, point CMake at its package with `CMAKE_PREFIX_PATH`. Otherwise CMake builds Slint from source and needs Rust 1.95 or newer on the build machine.

For the host, use an MSYS2 CLANG64 or CLANGARM64 shell and install the dependencies listed in the [Windows build workflow](.github/workflows/desktop-build.yml). For the viewer, configure from Linux or macOS. A Linux source build also needs the Fontconfig, xkbcommon, and Wayland development libraries.

On Windows, build the static HTTP library before configuring CMake.

```sh
bash packaging/build-static-libsoup.sh "$PWD/build/static-deps/libsoup"
export PKG_CONFIG_PATH="$(cygpath -am "$PWD/build/static-deps/libsoup/lib/pkgconfig")${PKG_CONFIG_PATH:+;$PKG_CONFIG_PATH}"
```

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
cmake --install build --prefix dist
```

On Windows, run `ctest --test-dir build --output-on-failure` for the protocol tests and `bash packaging/windows.sh dist` to verify the single executable package. On Android, install JDK 17, Gradle 8.11, and the SDK, NDK, and CMake versions in [the Android build](android/build.gradle.kts). Add the Rust target with `rustup target add aarch64-linux-android` and run `gradle -p android assembleDebug`.

## Publish a Windows release

Push an unused version tag for the commit you want to ship.

```sh
git tag -a v1.2.3 -m "CableScreen 1.2.3"
git push origin v1.2.3
```

Release runs build and publish the Windows x64 and ARM64 host ZIPs. Viewer builds are available as artifacts from branch and pull request runs. To fill in missing host archives for an existing tag, run **Build CableScreen** from the default branch and enter the tag in **release_tag**. [Build workflow](https://github.com/jmazyar/cable-screen/actions/workflows/desktop-build.yml)
