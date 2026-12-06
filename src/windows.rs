use std::{
    ffi::{OsStr, c_void},
    mem::{offset_of, size_of},
    net::Ipv4Addr,
    os::windows::ffi::OsStrExt,
    path::{Path, PathBuf},
    ptr::{null, null_mut},
    sync::mpsc,
    time::{Duration, Instant},
};

use anyhow::{Context, Result, bail, ensure};
use cpal::{
    FromSample, SizedSample,
    traits::{DeviceTrait, HostTrait, StreamTrait},
};
use enigo::{Axis, Button, Coordinate, Direction, Enigo, Key, Keyboard, Mouse, Settings};
use serde::Deserialize;
use windows_sys::{
    Win32::{
        Devices::{
            Display::{SDC_APPLY, SDC_TOPOLOGY_EXTEND, SetDisplayConfig},
            Enumeration::Pnp::*,
        },
        Foundation::WAIT_OBJECT_0,
        Graphics::Gdi::{DISPLAY_DEVICEW, EnumDisplayDevicesW},
        NetworkManagement::IpHelper::{
            FreeMibTable, GetIpNetTable2, MIB_IPNET_ROW2, MIB_IPNET_TABLE2,
        },
        Networking::WinSock::{AF_INET, NlnsIncomplete, NlnsPermanent},
        System::{
            Com::{COINIT_APARTMENTTHREADED, CoInitializeEx, CoUninitialize},
            SystemInformation::GetSystemDirectoryW,
            Threading::{GetExitCodeProcess, INFINITE, WaitForSingleObject},
        },
        UI::{
            Shell::{SEE_MASK_NOCLOSEPROCESS, SHELLEXECUTEINFOW, ShellExecuteExW},
            WindowsAndMessaging::{EDD_GET_DEVICE_INTERFACE_NAME, SW_HIDE},
        },
    },
    core::w,
};

use crate::streaming::{Feed, Geometry};

const DRIVER_INF: &str = "CableScreenVirtualDisplay.inf";

pub fn configure_cable_ipv4(index: u32) -> Result<()> {
    let exe = wide(std::env::current_exe()?);
    let args = wide(format!("--cable-ipv4-helper {index}"));
    let process =
        launch_elevated(&exe, &args).context("Approve the Windows prompt to configure IPv4.")?;
    ensure!(
        process.wait()? == 0,
        "Could not configure IPv4. Check that the selected Thunderbolt or USB4 adapter is connected and has no IPv4 address."
    );
    Ok(())
}

pub fn assign_cable_ipv4(index: u32) -> Result<()> {
    use windows_sys::Win32::{
        NetworkManagement::{
            IpHelper::{
                CreateUnicastIpAddressEntry, DeleteUnicastIpAddressEntry, GetIfEntry2,
                GetUnicastIpAddressEntry, InitializeUnicastIpAddressEntry, MIB_IF_ROW2,
                MIB_UNICASTIPADDRESS_ROW,
            },
            Ndis::MediaConnectStateConnected,
        },
        Networking::WinSock::{IpDadStatePreferred, IpDadStateTentative, SOCKADDR_IN},
    };
    ensure!(
        crate::network::adapters()
            .iter()
            .any(|adapter| adapter.cable_setup_index() == Some(index)),
        "Select a Thunderbolt or USB4 adapter without an IPv4 address."
    );
    let mut interface = MIB_IF_ROW2 {
        InterfaceIndex: index,
        ..Default::default()
    };
    ensure!(
        unsafe { GetIfEntry2(&mut interface) } == 0
            && interface.MediaConnectState == MediaConnectStateConnected,
        "Connect the Thunderbolt or USB4 cable first."
    );
    let mut random = [0; 2];
    getrandom::fill(&mut random).map_err(|error| anyhow::anyhow!("{error}"))?;
    let mut row = MIB_UNICASTIPADDRESS_ROW::default();
    unsafe { InitializeUnicastIpAddressEntry(&mut row) };
    row.InterfaceIndex = index;
    row.OnLinkPrefixLength = 16;
    // RFC 3927 reserves the first and last /24 of 169.254/16.
    let mut address = SOCKADDR_IN {
        sin_family: AF_INET,
        ..Default::default()
    };
    address.sin_addr.S_un.S_addr = u32::from_ne_bytes([169, 254, 1 + random[0] % 254, random[1]]);
    row.Address.Ipv4 = address;
    let status = unsafe { CreateUnicastIpAddressEntry(&row) };
    ensure!(status == 0, "Windows rejected the IPv4 address ({status}).");
    for _ in 0..20 {
        let status = unsafe { GetUnicastIpAddressEntry(&mut row) };
        if status != 0 {
            break;
        }
        if row.DadState == IpDadStatePreferred {
            return Ok(());
        }
        if row.DadState != IpDadStateTentative {
            break;
        }
        std::thread::sleep(Duration::from_millis(500));
    }
    unsafe { DeleteUnicastIpAddressEntry(&row) };
    bail!("Windows could not confirm a unique link-local address. Try again.")
}

fn wide(value: impl AsRef<OsStr>) -> Vec<u16> {
    value.as_ref().encode_wide().chain([0]).collect()
}

pub fn network_interfaces() -> Vec<(u32, String, String)> {
    use windows_sys::Win32::NetworkManagement::IpHelper::{
        GetIfTable2, MIB_IF_ROW2, MIB_IF_TABLE2,
    };
    let decode = |buffer: &[u16]| {
        let end = buffer
            .iter()
            .position(|&unit| unit == 0)
            .unwrap_or(buffer.len());
        String::from_utf16_lossy(&buffer[..end])
    };
    unsafe {
        let mut table = null_mut();
        if GetIfTable2(&mut table) != 0 || table.is_null() {
            return vec![];
        }
        let first = table
            .cast::<u8>()
            .add(offset_of!(MIB_IF_TABLE2, Table))
            .cast::<MIB_IF_ROW2>();
        let rows = std::slice::from_raw_parts(first, (*table).NumEntries as usize);
        let interfaces = rows
            .iter()
            .filter(|row| {
                use windows_sys::Win32::NetworkManagement::Ndis::MediaConnectStateConnected;
                // FilterInterface is bit 1 in MIB_IF_ROW2.InterfaceAndOperStatusFlags.
                row.InterfaceAndOperStatusFlags._bitfield & 0b10 == 0
                    && row.MediaConnectState == MediaConnectStateConnected
            })
            .map(|row| {
                (
                    row.InterfaceIndex,
                    decode(&row.Alias),
                    decode(&row.Description),
                )
            })
            .collect();
        FreeMibTable(table.cast());
        interfaces
    }
}

pub fn ipv4_interfaces() -> Vec<(u32, String, String, Ipv4Addr, u8)> {
    use windows_sys::Win32::{
        Foundation::ERROR_BUFFER_OVERFLOW,
        NetworkManagement::{
            IpHelper::{
                GAA_FLAG_SKIP_ANYCAST, GAA_FLAG_SKIP_DNS_SERVER, GAA_FLAG_SKIP_MULTICAST,
                GetAdaptersAddresses, IF_TYPE_SOFTWARE_LOOPBACK, IP_ADAPTER_ADDRESSES_LH,
            },
            Ndis::IfOperStatusUp,
        },
        Networking::WinSock::SOCKADDR_IN,
    };

    fn decode(value: *const u16) -> String {
        if value.is_null() {
            return String::new();
        }
        unsafe {
            let len = (0..).take_while(|&offset| *value.add(offset) != 0).count();
            String::from_utf16_lossy(std::slice::from_raw_parts(value, len))
        }
    }

    let mut size = 15_000;
    for _ in 0..3 {
        let mut buffer = vec![0u64; (size as usize).div_ceil(size_of::<u64>())];
        let first = buffer.as_mut_ptr().cast::<IP_ADAPTER_ADDRESSES_LH>();
        let status = unsafe {
            GetAdaptersAddresses(
                u32::from(AF_INET),
                GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER,
                null(),
                first,
                &mut size,
            )
        };
        if status == ERROR_BUFFER_OVERFLOW {
            continue;
        }
        if status != 0 {
            break;
        }
        let mut interfaces = Vec::new();
        let mut current = first;
        unsafe {
            while let Some(adapter) = current.as_ref() {
                current = adapter.Next;
                if adapter.OperStatus != IfOperStatusUp
                    || adapter.IfType == IF_TYPE_SOFTWARE_LOOPBACK
                {
                    continue;
                }
                let name = decode(adapter.FriendlyName);
                let description = decode(adapter.Description);
                let index = adapter.Anonymous1.Anonymous.IfIndex;
                let mut next = adapter.FirstUnicastAddress;
                // Match the GTK host: list addresses reported for an active adapter.
                // Duplicate-address detection still applies when we add an address.
                while let Some(entry) = next.as_ref() {
                    next = entry.Next;
                    let socket = entry.Address.lpSockaddr;
                    if socket.is_null()
                        || (*socket).sa_family != AF_INET
                        || entry.Address.iSockaddrLength < size_of::<SOCKADDR_IN>() as i32
                    {
                        continue;
                    }
                    let address = (*socket.cast::<SOCKADDR_IN>()).sin_addr.S_un.S_addr;
                    interfaces.push((
                        index,
                        name.clone(),
                        description.clone(),
                        Ipv4Addr::from(address.to_ne_bytes()),
                        entry.OnLinkPrefixLength,
                    ));
                }
            }
        }
        return interfaces;
    }
    Vec::new()
}

pub fn neighbors(index: u32) -> Vec<Ipv4Addr> {
    unsafe {
        let mut table = null_mut();
        if GetIpNetTable2(AF_INET, &mut table) != 0 || table.is_null() {
            return vec![];
        }
        // The API allocates NumEntries rows, even though its C declaration uses a one-row placeholder.
        let first = table
            .cast::<u8>()
            .add(offset_of!(MIB_IPNET_TABLE2, Table))
            .cast::<MIB_IPNET_ROW2>();
        let entries = std::slice::from_raw_parts(first, (*table).NumEntries as usize);
        let result = entries
            .iter()
            .filter(|entry| {
                entry.InterfaceIndex == index
                    && entry.PhysicalAddressLength != 0
                    && entry.State > NlnsIncomplete
                    && entry.State != NlnsPermanent
                    && entry.Anonymous.Flags & 1 == 0
            })
            .map(|entry| Ipv4Addr::from(entry.Address.Ipv4.sin_addr.S_un.S_addr.to_ne_bytes()))
            .collect();
        FreeMibTable(table.cast());
        result
    }
}

pub fn is_virtual_monitor(name: &str) -> bool {
    let name = wide(name);
    for index in 0.. {
        let mut device = DISPLAY_DEVICEW {
            cb: size_of::<DISPLAY_DEVICEW>() as u32,
            ..Default::default()
        };
        if unsafe {
            EnumDisplayDevicesW(
                name.as_ptr(),
                index,
                &mut device,
                EDD_GET_DEVICE_INTERFACE_NAME,
            )
        } == 0
        {
            return false;
        }
        let length = device
            .DeviceID
            .iter()
            .position(|character| *character == 0)
            .unwrap_or(device.DeviceID.len());
        if String::from_utf16_lossy(&device.DeviceID[..length])
            .to_ascii_uppercase()
            .contains("#CSX0001#")
        {
            return true;
        }
    }
    false
}

pub fn extend_desktop() {
    unsafe { SetDisplayConfig(0, null(), 0, null(), SDC_APPLY | SDC_TOPOLOGY_EXTEND) };
}

pub struct VirtualDevice {
    handle: HSWDEVICE,
    // SwDeviceClose waits for callbacks before this context is dropped.
    _callback: Box<mpsc::Sender<i32>>,
}

impl VirtualDevice {
    fn open(cancelled: impl Fn() -> bool) -> Result<Self> {
        unsafe extern "system" fn created(
            _: HSWDEVICE,
            status: i32,
            context: *const c_void,
            _: *const u16,
        ) {
            let sender = unsafe { &*context.cast::<mpsc::Sender<i32>>() };
            let _ = sender.send(status);
        }

        let (sender, receiver) = mpsc::channel();
        let context = Box::new(sender);
        let info = SW_DEVICE_CREATE_INFO {
            cbSize: size_of::<SW_DEVICE_CREATE_INFO>() as u32,
            pszInstanceId: w!("CableScreenVirtualDisplay"),
            pszzHardwareIds: w!("CableScreenVirtualDisplay\0"),
            CapabilityFlags: (SWDeviceCapabilitiesRemovable
                | SWDeviceCapabilitiesSilentInstall
                | SWDeviceCapabilitiesDriverRequired) as u32,
            pszDeviceDescription: w!("CableScreen Virtual Display"),
            ..Default::default()
        };
        let mut device = Self {
            handle: null_mut(),
            _callback: context,
        };
        let status = unsafe {
            SwDeviceCreate(
                w!("CableScreen"),
                w!("HTREE\\ROOT\\0"),
                &info,
                0,
                null(),
                Some(created),
                (&*device._callback as *const mpsc::Sender<i32>).cast(),
                &mut device.handle,
            )
        };
        ensure!(
            status >= 0,
            "Windows could not create the virtual display (0x{:08X}). Install the signed CableScreen driver first.",
            status as u32
        );
        let deadline = Instant::now() + Duration::from_secs(10);
        while !cancelled() && Instant::now() < deadline {
            match receiver.recv_timeout(Duration::from_millis(100)) {
                Ok(status) => {
                    ensure!(
                        status >= 0,
                        "Windows could not start the virtual display driver (0x{:08X}).",
                        status as u32
                    );
                    return Ok(device);
                }
                Err(mpsc::RecvTimeoutError::Timeout) => (),
                Err(error) => return Err(error.into()),
            }
        }
        bail!("Virtual display startup timed out or was cancelled.")
    }
}

impl Drop for VirtualDevice {
    fn drop(&mut self) {
        if !self.handle.is_null() {
            unsafe { SwDeviceClose(self.handle) };
        }
    }
}

pub fn bundled_driver() -> Option<PathBuf> {
    let folder = std::env::current_exe().ok()?.parent()?.join("driver");
    let architecture = if cfg!(target_arch = "aarch64") {
        "arm64"
    } else {
        "x64"
    };
    [
        folder.join(architecture).join(DRIVER_INF),
        folder.join(DRIVER_INF),
    ]
    .into_iter()
    .find(|inf| {
        inf.is_file() && inf.with_extension("cat").is_file() && inf.with_extension("dll").is_file()
    })
}

pub fn manage_driver(inf: Option<&Path>) -> Result<String> {
    use base64::{Engine, engine::general_purpose::STANDARD};

    let action = if inf.is_some() { "Install" } else { "Remove" };
    let mut command = format!(
        "& {{\n{}\n}} -NoPause -Action {action}",
        include_str!("../driver/Manage-Driver.ps1")
    );
    if let Some(inf) = inf {
        let path = std::path::absolute(inf)?;
        ensure!(
            path.file_name()
                .and_then(OsStr::to_str)
                .is_some_and(|name| name.eq_ignore_ascii_case(DRIVER_INF))
                && path.is_file()
                && path.with_extension("cat").is_file()
                && path.with_extension("dll").is_file(),
            "Choose CableScreenVirtualDisplay.inf from the signed package containing the INF, CAT and DLL files."
        );
        let path = path
            .to_str()
            .context("Unsupported driver file path.")?
            .replace('\'', "''");
        command.push_str(&format!(" -InfPath '{path}'"));
    }
    let encoded = STANDARD.encode(
        command
            .encode_utf16()
            .flat_map(u16::to_le_bytes)
            .collect::<Vec<_>>(),
    );
    let args = format!("-NoProfile -NonInteractive -EncodedCommand {encoded}");
    let mut system = [0u16; 260];
    let length = unsafe { GetSystemDirectoryW(system.as_mut_ptr(), system.len() as u32) } as usize;
    ensure!(
        length > 0 && length < system.len(),
        "Cannot locate Windows PowerShell."
    );
    let executable = format!(
        "{}\\WindowsPowerShell\\v1.0\\powershell.exe",
        String::from_utf16_lossy(&system[..length])
    );
    let executable = wide(executable);
    let args = wide(args);

    let process = launch_elevated(&executable, &args)
        .context("Windows did not start elevated driver management.")?;
    let code = process.wait()?;
    match code {
        0 if inf.is_some() => Ok("Driver installed. Select Virtual Extend and press Start.".into()),
        0 => Ok("CableScreen virtual display driver removed.".into()),
        3010 => Ok("Windows needs to restart to finish the driver operation.".into()),
        2 => bail!(
            "Windows could not verify the driver catalog. Choose a valid signed package for this PC."
        ),
        3 => bail!("Stop Virtual Extend before removing the driver."),
        _ => bail!("Windows driver operation failed (exit code {code})."),
    }
}

struct Process(std::os::windows::io::OwnedHandle);

impl Process {
    fn wait(&self) -> Result<u32> {
        use std::os::windows::io::AsRawHandle;
        let handle = self.0.as_raw_handle();
        let mut code = 1;
        let waited = unsafe { WaitForSingleObject(handle, INFINITE) };
        let read = unsafe { GetExitCodeProcess(handle, &mut code) };
        ensure!(
            waited == WAIT_OBJECT_0 && read != 0,
            "Could not read the elevated operation result."
        );
        Ok(code)
    }
}

fn launch_elevated(executable: &[u16], arguments: &[u16]) -> Result<Process> {
    use std::os::windows::io::{FromRawHandle, OwnedHandle};
    let com = unsafe { CoInitializeEx(null(), COINIT_APARTMENTTHREADED as u32) };
    let mut process = SHELLEXECUTEINFOW {
        cbSize: size_of::<SHELLEXECUTEINFOW>() as u32,
        fMask: SEE_MASK_NOCLOSEPROCESS,
        lpVerb: w!("runas"),
        lpFile: executable.as_ptr(),
        lpParameters: arguments.as_ptr(),
        nShow: SW_HIDE,
        ..Default::default()
    };
    let launched = unsafe { ShellExecuteExW(&mut process) };
    let error = std::io::Error::last_os_error();
    if com >= 0 {
        unsafe { CoUninitialize() };
    }
    if launched == 0 {
        return Err(error.into());
    }
    ensure!(
        !process.hProcess.is_null(),
        "Windows did not return an elevated process handle."
    );
    Ok(Process(unsafe {
        OwnedHandle::from_raw_handle(process.hProcess)
    }))
}

pub struct VirtualDisplay {
    stop: std::os::windows::io::OwnedHandle,
    process: Process,
}

impl VirtualDisplay {
    pub fn start() -> Result<Self> {
        use std::os::windows::io::{FromRawHandle, OwnedHandle};
        use windows_sys::Win32::{
            Foundation::{ERROR_ALREADY_EXISTS, GetLastError, LocalFree, SetLastError},
            Security::{
                Authorization::{
                    ConvertStringSecurityDescriptorToSecurityDescriptorW, SDDL_REVISION_1,
                },
                SECURITY_ATTRIBUTES,
            },
            System::Threading::CreateEventW,
        };
        let mut bytes = [0; 16];
        getrandom::fill(&mut bytes)
            .map_err(|error| anyhow::anyhow!("Cannot create a virtual display session: {error}"))?;
        let nonce: String = bytes.iter().map(|byte| format!("{byte:02x}")).collect();
        let pid = std::process::id();
        let event_name = helper_event(pid, &nonce);
        let mut descriptor = null_mut();
        let converted = unsafe {
            ConvertStringSecurityDescriptorToSecurityDescriptorW(
                w!("D:P(A;;GA;;;SY)(A;;0x00100000;;;BA)(A;;GA;;;OW)"),
                SDDL_REVISION_1,
                &mut descriptor,
                null_mut(),
            )
        };
        if converted == 0 {
            return Err(std::io::Error::last_os_error().into());
        }
        let attributes = SECURITY_ATTRIBUTES {
            nLength: size_of::<SECURITY_ATTRIBUTES>() as u32,
            lpSecurityDescriptor: descriptor,
            bInheritHandle: 0,
        };
        let event = unsafe {
            SetLastError(0);
            CreateEventW(&attributes, 1, 0, event_name.as_ptr())
        };
        let error = unsafe { GetLastError() };
        unsafe { LocalFree(descriptor) };
        if event.is_null() {
            return Err(std::io::Error::from_raw_os_error(error as i32).into());
        }
        let stop = unsafe { OwnedHandle::from_raw_handle(event) };
        ensure!(
            error != ERROR_ALREADY_EXISTS,
            "A virtual display session already has this identifier."
        );
        let executable = wide(std::env::current_exe()?);
        let arguments = wide(format!("--virtual-helper {pid}:{nonce}"));
        let process = launch_elevated(&executable, &arguments)
            .context("Approve the Windows prompt to start Virtual Extend.")?;
        Ok(Self { stop, process })
    }

    pub fn finished(&self) -> bool {
        use std::os::windows::io::AsRawHandle;
        unsafe { WaitForSingleObject(self.process.0.as_raw_handle(), 0) == WAIT_OBJECT_0 }
    }
}

impl Drop for VirtualDisplay {
    fn drop(&mut self) {
        use std::os::windows::io::AsRawHandle;
        use windows_sys::Win32::System::Threading::SetEvent;
        unsafe {
            SetEvent(self.stop.as_raw_handle());
            WaitForSingleObject(self.process.0.as_raw_handle(), 3000);
        }
    }
}

fn helper_event(pid: u32, nonce: &str) -> Vec<u16> {
    wide(format!("Local\\CableScreen.Virtual.{pid}.{nonce}"))
}

pub fn virtual_helper(spec: &str) -> Result<()> {
    use std::os::windows::io::{AsRawHandle, FromRawHandle, OwnedHandle};
    use windows_sys::Win32::System::Threading::{OpenEventW, OpenProcess, WaitForMultipleObjects};
    const SYNCHRONIZE: u32 = 0x00100000;
    let (pid, nonce) = spec
        .split_once(':')
        .context("Invalid virtual display session.")?;
    let pid: u32 = pid.parse()?;
    ensure!(
        pid != 0 && nonce.len() == 32 && nonce.bytes().all(|byte| byte.is_ascii_hexdigit()),
        "Invalid virtual display session."
    );
    let event = unsafe { OpenEventW(SYNCHRONIZE, 0, helper_event(pid, nonce).as_ptr()) };
    if event.is_null() {
        return Err(std::io::Error::last_os_error().into());
    }
    let event = unsafe { OwnedHandle::from_raw_handle(event) };
    let parent = unsafe { OpenProcess(SYNCHRONIZE, 0, pid) };
    if parent.is_null() {
        return Err(std::io::Error::last_os_error().into());
    }
    let parent = unsafe { OwnedHandle::from_raw_handle(parent) };
    let handles = [event.as_raw_handle(), parent.as_raw_handle()];
    let cancelled = || unsafe { WaitForMultipleObjects(2, handles.as_ptr(), 0, 0) }
        != windows_sys::Win32::Foundation::WAIT_TIMEOUT;
    if cancelled() {
        return Ok(());
    }
    let _device = VirtualDevice::open(cancelled)?;
    unsafe { WaitForMultipleObjects(2, handles.as_ptr(), 0, INFINITE) };
    Ok(())
}

pub fn audio(feed: Feed) -> Result<cpal::Stream> {
    fn stream<T>(
        device: &cpal::Device,
        config: cpal::StreamConfig,
        feed: Feed,
    ) -> Result<cpal::Stream>
    where
        T: SizedSample,
        i16: FromSample<T>,
    {
        let format = format!("{},{}", config.sample_rate, config.channels);
        let packet = (config.sample_rate as usize / 20) * usize::from(config.channels) * 2;
        let mut buffer = Vec::with_capacity(packet);
        let errors = feed.clone();
        Ok(device.build_input_stream(
            config,
            move |data: &[T], _| {
                for sample in data {
                    buffer.extend_from_slice(&(*sample).to_sample::<i16>().to_le_bytes());
                    if buffer.len() == packet {
                        feed.publish(
                            std::mem::replace(&mut buffer, Vec::with_capacity(packet)),
                            &format,
                        );
                    }
                }
            },
            move |error| errors.fail(error),
            Some(Duration::from_secs(3)),
        )?)
    }
    let device = cpal::default_host()
        .default_output_device()
        .context("No playback device.")?;
    let config = device.default_output_config()?;
    let stream = match config.sample_format() {
        cpal::SampleFormat::F32 => stream::<f32>(&device, config.config(), feed)?,
        cpal::SampleFormat::I16 => stream::<i16>(&device, config.config(), feed)?,
        cpal::SampleFormat::I32 => stream::<i32>(&device, config.config(), feed)?,
        cpal::SampleFormat::U16 => stream::<u16>(&device, config.config(), feed)?,
        other => bail!("Unsupported Windows playback format: {other}."),
    };
    stream.play()?;
    Ok(stream)
}

#[derive(Deserialize)]
#[serde(tag = "type", rename_all = "lowercase")]
enum Input {
    Move {
        x: f64,
        y: f64,
    },
    Click {
        x: f64,
        y: f64,
        button: u8,
    },
    Drag {
        x: f64,
        y: f64,
        #[serde(rename = "startX")]
        start_x: f64,
        #[serde(rename = "startY")]
        start_y: f64,
        button: u8,
    },
    Scroll {
        x: f64,
        y: f64,
        dx: i32,
        dy: i32,
    },
    Key {
        key: String,
        ctrl: bool,
        alt: bool,
        shift: bool,
    },
}

pub fn input(bytes: &[u8], geometry: &Geometry) -> Result<()> {
    let event: Input = serde_json::from_slice(bytes)?;
    let mut system =
        Enigo::new(&Settings::default()).map_err(|error| anyhow::anyhow!("{error}"))?;
    let move_to = |system: &mut Enigo, x: f64, y: f64| {
        ensure!(
            (0.0..=1.0).contains(&x) && (0.0..=1.0).contains(&y),
            "Invalid pointer coordinates."
        );
        let x = geometry.x + (x * f64::from(geometry.width.saturating_sub(1))).round() as i32;
        let y = geometry.y + (y * f64::from(geometry.height.saturating_sub(1))).round() as i32;
        system.move_mouse(x, y, Coordinate::Abs)?;
        Ok(())
    };
    let button = |button| match button {
        0 => Ok(Button::Left),
        1 => Ok(Button::Middle),
        2 => Ok(Button::Right),
        _ => Err(anyhow::anyhow!("Invalid mouse button.")),
    };
    match event {
        Input::Move { x, y } => move_to(&mut system, x, y)?,
        Input::Click { x, y, button: id } => {
            move_to(&mut system, x, y)?;
            system.button(button(id)?, Direction::Click)?;
        }
        Input::Drag {
            x,
            y,
            start_x,
            start_y,
            button: id,
        } => {
            let button = button(id)?;
            move_to(&mut system, start_x, start_y)?;
            system.button(button, Direction::Press)?;
            let moved = move_to(&mut system, x, y);
            let released = system.button(button, Direction::Release);
            moved?;
            released?;
        }
        Input::Scroll { x, y, dx, dy } => {
            move_to(&mut system, x, y)?;
            if dx != 0 {
                system.scroll(dx.clamp(-3, 3), Axis::Horizontal)?;
            }
            if dy != 0 {
                system.scroll(-dy.clamp(-3, 3), Axis::Vertical)?;
            }
        }
        Input::Key {
            key,
            ctrl,
            alt,
            mut shift,
        } => {
            let mut key = match key.as_str() {
                "Backspace" => Key::Backspace,
                "Tab" => Key::Tab,
                "Enter" => Key::Return,
                "Escape" => Key::Escape,
                "Delete" => Key::Delete,
                "Home" => Key::Home,
                "End" => Key::End,
                "PageUp" => Key::PageUp,
                "PageDown" => Key::PageDown,
                "ArrowUp" => Key::UpArrow,
                "ArrowDown" => Key::DownArrow,
                "ArrowLeft" => Key::LeftArrow,
                "ArrowRight" => Key::RightArrow,
                "F1" => Key::F1,
                "F2" => Key::F2,
                "F3" => Key::F3,
                "F4" => Key::F4,
                "F5" => Key::F5,
                "F6" => Key::F6,
                "F7" => Key::F7,
                "F8" => Key::F8,
                "F9" => Key::F9,
                "F10" => Key::F10,
                "F11" => Key::F11,
                "F12" => Key::F12,
                text if text.chars().count() == 1 => Key::Unicode(text.chars().next().unwrap()),
                _ => bail!("Unsupported key."),
            };
            if (ctrl || alt)
                && let Key::Unicode(character) = key
            {
                use windows_sys::Win32::UI::Input::KeyboardAndMouse::VkKeyScanW;
                let unit =
                    u16::try_from(u32::from(character)).context("Unsupported shortcut key.")?;
                let mapping = unsafe { VkKeyScanW(unit) };
                ensure!(
                    mapping != -1,
                    "The shortcut key is unavailable on the active keyboard layout."
                );
                shift |= mapping & 0x0100 != 0;
                key = Key::Other(u32::from((mapping as u16) & 0x00ff));
            }
            let mut held = Vec::new();
            let pressed = (|| {
                for (active, modifier) in
                    [(ctrl, Key::Control), (alt, Key::Alt), (shift, Key::Shift)]
                {
                    if active {
                        system.key(modifier, Direction::Press)?;
                        held.push(modifier);
                    }
                }
                system.key(key, Direction::Click)
            })();
            for modifier in held.into_iter().rev() {
                let _ = system.key(modifier, Direction::Release);
            }
            pressed?;
        }
    }
    Ok(())
}
