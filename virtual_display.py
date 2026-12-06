"""Own CableScreen's Windows software display device for one streaming session."""

import ctypes
from ctypes import wintypes
from contextlib import contextmanager
import threading
import time


HARDWARE_ID = 'CableScreenVirtualDisplay'
MONITOR_ID = '#CSX0001#'
SILENT_REMOVABLE_DRIVER_DEVICE = 0x01 | 0x02 | 0x08
APPLY_EXTENDED_TOPOLOGY = 0x80 | 0x04


class SoftwareDeviceInfo(ctypes.Structure):
    _fields_ = [
        ('size', wintypes.ULONG),
        ('instance_id', wintypes.LPCWSTR),
        ('hardware_ids', wintypes.LPCWSTR),
        ('compatible_ids', wintypes.LPCWSTR),
        ('container_id', ctypes.c_void_p),
        ('flags', wintypes.ULONG),
        ('description', wintypes.LPCWSTR),
        ('location', wintypes.LPCWSTR),
        ('security', ctypes.c_void_p),
    ]


class DisplayDevice(ctypes.Structure):
    _fields_ = [
        ('size', wintypes.DWORD),
        ('name', wintypes.WCHAR * 32),
        ('description', wintypes.WCHAR * 128),
        ('flags', wintypes.DWORD),
        ('device_id', wintypes.WCHAR * 128),
        ('device_key', wintypes.WCHAR * 128),
    ]


def monitor_is_connected(user32):
    enumerate_device = user32.EnumDisplayDevicesW
    enumerate_device.argtypes = [
        wintypes.LPCWSTR, wintypes.DWORD, ctypes.POINTER(DisplayDevice), wintypes.DWORD
    ]
    enumerate_device.restype = wintypes.BOOL
    adapter = DisplayDevice(size=ctypes.sizeof(DisplayDevice))
    monitor = DisplayDevice(size=ctypes.sizeof(DisplayDevice))
    index = 0
    while enumerate_device(None, index, ctypes.byref(adapter), 0):
        display_index = 0
        while enumerate_device(adapter.name, display_index, ctypes.byref(monitor), 1):
            if MONITOR_ID in monitor.device_id.upper():
                return True
            display_index += 1
        index += 1
    return False


@contextmanager
def virtual_display():
    cfgmgr = ctypes.WinDLL('Cfgmgr32')
    callback_type = ctypes.WINFUNCTYPE(
        None, wintypes.HANDLE, ctypes.c_long, ctypes.c_void_p, wintypes.LPCWSTR
    )
    cfgmgr.SwDeviceCreate.argtypes = [
        wintypes.LPCWSTR, wintypes.LPCWSTR, ctypes.POINTER(SoftwareDeviceInfo),
        wintypes.ULONG, ctypes.c_void_p, callback_type, ctypes.c_void_p,
        ctypes.POINTER(wintypes.HANDLE),
    ]
    cfgmgr.SwDeviceCreate.restype = ctypes.c_long
    cfgmgr.SwDeviceClose.argtypes = [wintypes.HANDLE]
    cfgmgr.SwDeviceClose.restype = None

    ready = threading.Event()
    creation_status = 0

    @callback_type
    def created(handle, status, context, instance_id):
        nonlocal creation_status
        creation_status = status
        ready.set()

    hardware_ids = ctypes.create_unicode_buffer(HARDWARE_ID + '\0')
    info = SoftwareDeviceInfo(
        ctypes.sizeof(SoftwareDeviceInfo), HARDWARE_ID,
        ctypes.cast(hardware_ids, wintypes.LPCWSTR), None, None,
        SILENT_REMOVABLE_DRIVER_DEVICE, 'CableScreen Virtual Display', None, None,
    )
    handle = wintypes.HANDLE()
    status = cfgmgr.SwDeviceCreate(
        'CableScreen', r'HTREE\ROOT\0', ctypes.byref(info), 0, None, created,
        None, ctypes.byref(handle),
    )
    if status < 0:
        raise OSError(f'Windows could not create the CableScreen software device (0x{status & 0xFFFFFFFF:08X}).')
    try:
        if not ready.wait(10):
            raise TimeoutError('Windows did not finish creating the CableScreen software device.')
        if creation_status < 0:
            raise OSError(f'The CableScreen software device failed to start (0x{creation_status & 0xFFFFFFFF:08X}).')
        yield
    finally:
        cfgmgr.SwDeviceClose(handle)


def find_virtual_monitor():
    import mss

    from displays import primary_geometry, select_extended

    user32 = ctypes.WinDLL('User32')
    user32.SetDisplayConfig.argtypes = [
        wintypes.UINT, ctypes.c_void_p, wintypes.UINT, ctypes.c_void_p, wintypes.UINT
    ]
    user32.SetDisplayConfig.restype = wintypes.LONG

    deadline = time.monotonic() + 12
    next_extend = time.monotonic() + 1
    while time.monotonic() < deadline:
        with mss.mss() as screen:
            monitors = screen.monitors
            for index, monitor in enumerate(monitors[1:], 1):
                if MONITOR_ID in (monitor.get('unique_id') or '').upper():
                    return select_extended(monitors, primary_geometry(), index)
        if time.monotonic() >= next_extend and monitor_is_connected(user32):
            user32.SetDisplayConfig(0, None, 0, None, APPLY_EXTENDED_TOPOLOGY)
            next_extend = time.monotonic() + 2
        time.sleep(0.25)
    raise TimeoutError(
        'CableScreen Virtual Display did not become active. '
        'Check that its signed driver package is installed and Windows can extend the desktop.'
    )
