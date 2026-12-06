"""Find the non-primary desktop monitor using physical Windows coordinates."""

def select_extended(monitors, primary, requested=None):
    """MSS monitor 0 is the bounding box, not an actual screen."""
    def geometry(m):
        return tuple(m[k] for k in ('left','top','width','height'))
    candidates = [i for i,m in enumerate(monitors[1:], 1) if geometry(m) != tuple(primary)]
    if not any(geometry(m)==tuple(primary) for m in monitors[1:]):
        raise ValueError('Primary display could not be matched; check display configuration.')
    if requested is not None:
        if requested not in candidates:
            raise ValueError('Select an active non-primary monitor, not the primary display.')
        return requested
    if not candidates:
        raise ValueError('No secondary display is active. Enable a virtual display or connect a display emulator, then press Win+P and choose Extend.')
    if len(candidates) > 1:
        raise ValueError(f'Found {len(candidates)} secondary displays. Use List displays and enter the intended monitor index (CLI: --list-monitors and --monitor N).')
    return candidates[0]

def primary_geometry():
    """Get bounds of the Windows primary monitor, in physical pixels."""
    import ctypes
    from ctypes import wintypes
    user32 = ctypes.windll.user32
    # MSS sets process DPI awareness; matching its pixel coordinates is important.
    class MONITORINFO(ctypes.Structure):
        _fields_ = [('cbSize',wintypes.DWORD),('rcMonitor',wintypes.RECT),
                    ('rcWork',wintypes.RECT),('dwFlags',wintypes.DWORD)]
    user32.MonitorFromPoint.argtypes=[wintypes.POINT,wintypes.DWORD]
    user32.MonitorFromPoint.restype=wintypes.HANDLE
    user32.GetMonitorInfoW.argtypes=[wintypes.HANDLE,ctypes.POINTER(MONITORINFO)]
    user32.GetMonitorInfoW.restype=wintypes.BOOL
    handle=user32.MonitorFromPoint(wintypes.POINT(0,0),1)
    info=MONITORINFO()
    info.cbSize=ctypes.sizeof(info)
    if not user32.GetMonitorInfoW(handle,ctypes.byref(info)):
        raise ctypes.WinError()
    r=info.rcMonitor
    return (r.left,r.top,r.right-r.left,r.bottom-r.top)
