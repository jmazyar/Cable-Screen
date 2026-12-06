# CableScreen

CableScreen streams a Windows desktop to macOS over a local network. Use a Mac browser to mirror the primary Windows display or view a second desktop, play Windows audio, and optionally control the desktop with the Mac keyboard and mouse.

## Requirements

- **Windows host:** Python 3 and an active desktop session. The included launcher creates a local virtual environment and installs the streaming dependencies.
- **Mac viewer:** Safari or Chrome and a network connection to the Windows host.
- **Extended desktop:** Use an existing Windows secondary display or build and install the CableScreen virtual display driver. The virtual display driver targets Windows 11. This repository contains its source.

## Connect Windows and macOS

Use a direct Ethernet link, a compatible Thunderbolt networking link, or a trusted local network. A direct Thunderbolt connection works when Windows exposes a USB4 or Thunderbolt network adapter and macOS shows a connected Thunderbolt Bridge. The cable carries network traffic to the browser.

On Windows, run `ipconfig` to identify the adapter and its IPv4 address. On the Mac, open **System Settings → Network**, select the connection, and note its IPv4 address. Self-assigned `169.254.x.x` addresses can work when both computers have one on the direct connection. If needed, assign unused addresses on the same subnet to the two cable interfaces, with no gateway or DNS on those interfaces.

## Start CableScreen

1. On Windows, double-click **Start-CableScreen.bat**. It uses your installed Python to create a local environment and install the streaming dependencies.
2. Select the Windows network adapter connected to the Mac and enter the Mac's IPv4 address.
3. Choose a display mode and click **Start**.

   | Mode | Windows display |
   | --- | --- |
   | Mirror | The main display by default. |
   | Existing display | An existing secondary display, such as a monitor or display emulator. Use **Settings → Extend Windows desktop** if necessary. |
   | Extend | A temporary CableScreen virtual monitor. Available after the signed CableScreen driver package described below is staged. |

4. Open the URL shown by the Windows launcher in Safari or Chrome on the Mac. The stream connects automatically. Select **Fullscreen** to fill the display.
5. For audio, leave **Windows audio** selected on the host and click **Enable audio** in the browser. For input, select **Allow Mac keyboard and mouse** before starting, then click **Control Windows** and focus the picture in the browser.

The stream defaults to a maximum of **2560×1600**. Set the Windows display to the intended resolution and select a matching stream setting. The viewer preserves the aspect ratio. Audio captures the Windows default playback device. Keyboard and mouse input goes to the Windows desktop session, with browser and OS shortcuts subject to interception.

If the Mac can reach the PC but the viewer does not load, verify the adapter address and whether Windows Firewall permits inbound TCP port 8765 on that interface from the Mac's address. The stream and input use unencrypted HTTP, so use a trusted network.

## CableScreen virtual display driver

The [native driver project](driver/CableScreenVirtualDisplay.vcxproj) is a Windows 11 user-mode IddCx driver derived from Microsoft's [indirect display sample](https://github.com/microsoft/Windows-driver-samples/tree/d5569c08aa2818c6240744bb47a00f67f20fdb54/video/IndirectDisplay). It defines one CableScreen monitor with 2560×1600, 1920×1200 and 1280×800 modes at 60 Hz. The [Microsoft Public License](driver/LICENSE) applies to the driver source derived from that sample.

The repository contains source. To build the driver package, use Visual Studio with Desktop development with C++, a matching Windows SDK and Windows Driver Kit. From a Visual Studio Developer PowerShell:

    powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\driver\Build-Driver.ps1 -Platform x64

Use `-Platform ARM64` for an ARM64 Windows host. The build outputs an unsigned driver package for submission to the [Windows driver signing process](https://learn.microsoft.com/en-us/windows-hardware/drivers/install/driver-signing). Windows must accept the signed catalog and its INF and DLL. On the host, use **Settings → Install CableScreen driver** and select the signed package's `CableScreenVirtualDisplay.inf`. The Windows administrator prompt applies to driver installation.

Use **Settings → Check driver** after staging the package, then select **Extend** and start the stream. CableScreen creates the software device for that run, requests the Windows extended layout if needed, and selects the CableScreen monitor by its own monitor ID. When the streaming process stops, Windows removes the temporary monitor. The driver package stays staged for future sessions.

### Remove the driver

1. Stop **Extend** in every CableScreen window.
2. Select **Settings → Remove CableScreen driver** and approve the Windows prompt. On an administrator PowerShell, the equivalent is:

       powershell.exe -NoProfile -ExecutionPolicy RemoteSigned -File .\driver\Manage-Driver.ps1 -Action Remove

The removal tool clears the inactive CableScreen device entry and uninstalls matching CableScreen display packages from the Windows driver store. It checks the provider, class, and original INF name. Mirror and a physically attached extended display remain available.

## Command line

The example addresses below are placeholders. Use the actual host and viewer IPv4 addresses for your connection.

```powershell
.\.venv\Scripts\python.exe host.py --bind 192.0.2.10 --viewer-ip 192.0.2.20 --mirror --audio --input
.\.venv\Scripts\python.exe host.py --bind 192.0.2.10 --viewer-ip 192.0.2.20 --virtual-display
.\.venv\Scripts\python.exe host.py --list-monitors
.\.venv\Scripts\python.exe -m unittest -v
```

Choose **List displays** or `--list-monitors` to find the capture index if there are multiple active secondary displays. Existing display mode accepts `--monitor <index>`. The CableScreen driver mode chooses its monitor automatically.
