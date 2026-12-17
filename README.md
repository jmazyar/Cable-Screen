<h1><img src="assets/cablescreen.svg" width="36" align="absmiddle" alt=""> CableScreen</h1>

<p align="center">
  Stream your Windows desktop to another screen over a cable or local network.<br>
  The host is a <b>single portable file</b>. View the stream in a browser or in the native app for Android, Linux, and macOS.
</p>

<p align="center">
  <a href="https://github.com/jmazyar/cable-screen/releases/latest"><img alt="Latest release" src="https://img.shields.io/github/v/release/jmazyar/cable-screen?label=release&sort=semver"></a>
  <a href="https://github.com/jmazyar/cable-screen/releases"><img alt="Downloads" src="https://img.shields.io/github/downloads/jmazyar/cable-screen/total?label=downloads&color=brightgreen"></a>
  <a href="https://isocpp.org/"><img alt="Built with C++20" src="https://img.shields.io/badge/built%20with-C%2B%2B20-00599C?logo=cplusplus&logoColor=white"></a>
  <a href="https://slint.dev/"><img alt="Built with Slint" src="https://img.shields.io/badge/built%20with-Slint-2379F4?logo=slint&logoColor=white"></a>
</p>

<p align="center">
  <a href="#download"><img alt="Download the latest version" height="50" src="https://img.shields.io/badge/%E2%AC%87%20Download%20the%20latest%20version-16A34A?style=for-the-badge&logo=github&logoColor=white"></a>
</p>

![CableScreen host window while streaming](assets/cablescreen-host.png)

## Contents

1. [Download](#download)
2. [Windows host](#windows-host)
   - [HTTPS and screen wake lock](#https-and-screen-wake-lock)
3. [Viewer](#viewer)
4. [Windows virtual display](#windows-virtual-display)
5. [Build from source](#build-from-source)
6. [Publish a release](#publish-a-release)

## Download

Download the file for your device from the [latest release](https://github.com/jmazyar/cable-screen/releases/latest):

| App | Platform | File |
| --- | --- | --- |
| Host | Windows 10 and 11 | [x64](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Windows-x64.exe) or [ARM64](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Windows-arm64.exe) |
| Viewer | macOS | [Apple silicon](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Viewer-macOS-arm64.zip) or [Intel](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Viewer-macOS-x64.zip) |
| Viewer | Linux | [x64](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Viewer-Linux-x64.tar.gz) or [ARM64](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Viewer-Linux-arm64.tar.gz) |
| Viewer | Android | [ARM64](https://github.com/jmazyar/cable-screen/releases/latest/download/CableScreen-Viewer-Android-arm64.apk) |
| Viewer | Any browser | Nothing to install: open the viewer URL the host shows |

The files are unsigned:

- **Windows:** if SmartScreen warns, choose **More info**, then **Run anyway**.
- **macOS:** move the app out of Downloads first, then Control-click it and choose **Open** the first time.
- **Android:** allow installing apps from unknown sources when asked.

## Windows host

Download **CableScreen-Windows-x64.exe** or **CableScreen-Windows-arm64.exe** from the [latest release](https://github.com/jmazyar/cable-screen/releases/latest) and run it. The host is a single portable executable: it needs no installer, no DLLs and no other files beside it, so it also runs from a USB drive. The matching ZIP contains the same executable plus the licenses of the statically linked libraries.

1. Connect the host and viewer to the same trusted Wi-Fi, Ethernet, or Thunderbolt network.
2. Select the Windows network adapter. For a test on the host itself, select **Loopback** and leave the viewer address blank.
3. Type the viewer’s IPv4 address, or open the dropdown at the end of the field to pick an address discovered on the selected adapter. **Refresh adapters and displays** updates the adapters, displays and discovered viewers.
4. Choose **Mirror**, **Existing display**, or **Extend with CableScreen driver**, then click **Start**.
5. Open the viewer URL in a browser or in CableScreen Viewer. **Copy** puts it on the clipboard.

Under **Play audio on**, choose **Host PC** to keep sound on the Windows machine, or **Viewer PC** to send it to the viewer instead. On Windows 11 (and Windows 10 build 20348 or later) the host’s speakers are muted while streaming and restored when you stop; on older versions the sound also keeps playing on the host. The viewer decides which of its own speakers to use.

Use **Low bandwidth** on a slower connection or **Sharp text** for documents and drawings on a fast connection. **Sharp text** preserves more color detail and uses more bandwidth. You can also lower **Maximum resolution** if playback stutters.

If discovery shows no candidates, enter the viewer’s IPv4 address directly. The viewer must be able to reach TCP port 8765 on the selected Windows adapter. By default the stream uses HTTP, so use a trusted network.

### HTTPS and screen wake lock

The browser can prevent the display from sleeping while connected when it is served over HTTPS and the viewer tab is visible. To enable HTTPS, enter a PEM certificate and matching private-key path in the host before starting the stream, or pass `--tls-cert PATH --tls-key PATH` to the command-line host. The certificate must be trusted by viewer devices and include the host IP address in its subject alternative names. Install the issuing CA or self-signed certificate in each viewer device’s trust store; do not bypass certificate warnings.

With HTTPS enabled, the viewer URL uses the configured port (8765 by default), and CableScreen Viewer connects over HTTP on the next port (8766 by default); the host shows that address under the viewer URL. Allow both ports through the host firewall when using both viewer types. Without HTTPS, the browser reports that screen wake lock is unavailable; an untrusted certificate will prevent the browser from opening the page normally. Native viewer builds request the platform’s screen-awake mechanism while connected and release it on disconnect.

## Viewer

Download the viewer for your platform from the [latest release](https://github.com/jmazyar/cable-screen/releases/latest), use the browser viewer, or build the native viewer from source. On Linux, run **CableScreenViewer**. On macOS, open **CableScreenViewer.app**. The Android build produces a debug-signed ARM64 APK for sideload testing.

On Ubuntu, the Linux viewer uses the system Fontconfig and keyboard libraries. Install `libfontconfig1`, `libxkbcommon0`, and `libxkbcommon-x11-0` if they are missing.

Enter the viewer URL and choose **Connect**. To hear the stream, set **Play audio on** to **Viewer PC** on the host. On the viewer, choose an output and click **Play audio**. Use **Mute** before changing viewer output devices. **System default** follows the viewer’s system audio routing.

Enable **Allow remote keyboard, mouse, touch and pen** on the host and choose **Control Windows** on the viewer. The native viewer sends keys, clicks, and taps. For native Windows touch and pen events, including pressure and tilt when the device reports them, open the browser viewer and turn on **Control Windows**. The browser path supports one active touch or pen contact at a time.

## Windows virtual display

**Existing display** shares a secondary display already present in Windows. **Extend with virtual display** adds a temporary monitor for the duration of the stream and removes it when you stop, so the viewer becomes a true second screen.

The first time, click **Install driver** and approve the Windows prompt. CableScreen downloads the signed [Virtual Display Driver](https://github.com/VirtualDrivers/Virtual-Display-Driver) (MIT license), checks its checksum and signature, and installs it. After that, choose **Extend with virtual display** and click **Start**. **Remove driver** uninstalls it; a Virtual Display Driver monitor set up by another app is left in place. If a virtual monitor is already on when you start, CableScreen streams that monitor.

To use your own signed CableScreen driver instead, click **Use own INF…** and choose `CableScreenVirtualDisplay.inf`. When both drivers are installed, CableScreen uses its own.

For a setup with no driver at all, plug an HDMI or DisplayPort dummy plug into the host and choose **Existing display**.

Build the driver from Visual Studio Developer PowerShell with Desktop development with C++ and a matching Windows SDK and WDK.

```powershell
powershell.exe -NoProfile -File .\driver\Build-Driver.ps1 -Platform x64
```

Use `-Platform ARM64` for ARM64. Submit the output for [Windows driver signing](https://learn.microsoft.com/en-us/windows-hardware/drivers/dashboard/driver-signing-offerings). The [Microsoft Public License](driver/LICENSE) applies to driver source derived from Microsoft’s IddCx sample.

## Build from source

Use CMake, Git, and a C++20 compiler. If Slint 1.19 is installed, point CMake at its package with `CMAKE_PREFIX_PATH`. Otherwise CMake builds Slint from source and needs Rust 1.95 or newer on the build machine.

For the host, use an MSYS2 CLANG64 or CLANGARM64 shell and install the packages listed in the [Windows build workflow](.github/workflows/desktop-build.yml): Clang, LLVM, CMake, Ninja, OpenSSL and libjpeg-turbo. CMake fetches Slint, cpp-httplib and nlohmann/json, and links every library statically, so the build produces one self-contained **CableScreen.exe**. For the viewer, configure from Linux or macOS. A Linux source build also needs the Fontconfig, xkbcommon, Wayland, and GIO development libraries.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
cmake --install build --prefix dist
```

On Windows, run `ctest --test-dir build --output-on-failure` for the protocol tests and `bash packaging/windows.sh dist` to confirm the executable imports only Windows system DLLs and to stage the third-party licenses. On Android, install JDK 17, Gradle 8.11, and the SDK, NDK, and CMake versions in [the Android build](android/build.gradle.kts). Add the Rust target with `rustup target add aarch64-linux-android` and run `gradle -p android assembleDebug`.

## Publish a release

Releases are started by hand. Open [the Build/Release workflow](https://github.com/jmazyar/cable-screen/actions/workflows/release.yml), click **Run workflow**, and fill in the form:

- **Use workflow from**: the branch whose latest commit you want to ship.
- **tag**: an unused version tag, such as `v0.1` or `v1.2.3`. A tag with a suffix, such as `v1.2.3-beta.1`, is published as a pre-release. The tag sets the version the apps report.
- **mode**: **Publish release** builds, tags the commit and publishes the release with generated notes and `SHA256SUMS.txt`. **Build only** makes the files as workflow artifacts without publishing; the tag is optional there.
- **Platforms**: tick the Windows hosts and viewers to build.

The run stops early if the tag is already published or points at another commit.
