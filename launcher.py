"""Small Windows GUI for choosing display mode and launching the host."""
import argparse
import tkinter as tk
from tkinter import ttk, messagebox, filedialog
import ctypes
import json
import subprocess
import sys
import threading
import queue
import os
from pathlib import Path

def network_addresses():
    command = """
    $ErrorActionPreference = 'Stop'
    [Console]::OutputEncoding = [System.Text.Encoding]::UTF8
    $adapters = @(foreach ($adapter in [Net.NetworkInformation.NetworkInterface]::GetAllNetworkInterfaces()) {
        if ($adapter.OperationalStatus -ne 'Up' -or $adapter.NetworkInterfaceType -eq 'Loopback') { continue }
        foreach ($entry in $adapter.GetIPProperties().UnicastAddresses) {
            if ($entry.Address.AddressFamily -ne 'InterNetwork') { continue }
            [pscustomobject]@{
                name = $adapter.Name
                description = $adapter.Description
                ip = $entry.Address.IPAddressToString
            }
        }
    })
    ConvertTo-Json -InputObject $adapters -Compress
    """
    result = subprocess.run(
        ['powershell.exe', '-NoProfile', '-NonInteractive', '-Command', command],
        capture_output=True, check=True, encoding='utf-8-sig', timeout=5,
        creationflags=subprocess.CREATE_NO_WINDOW,
    )
    return json.loads(result.stdout)

cli=argparse.ArgumentParser(description=__doc__)
cli.add_argument('--viewer-ip',default='',help='IPv4 address of the Mac viewer')
cli.add_argument('--start',action='store_true',help='Start Mirror after selecting the network adapter')
cli.add_argument('--input',action='store_true',help='Enable Mac keyboard and mouse for this run')
args=cli.parse_args()

root=tk.Tk()
root.title('CableScreen')
root.geometry('700x525')
root.minsize(520,420)
mode=tk.StringVar(value='Mirror')
adapter=tk.StringVar()
viewer_ip=tk.StringVar(value=args.viewer_ip)
adapter_addresses={}
monitor=tk.StringVar(value='')
quality=tk.StringVar(value='2560x1600')
audio_enabled=tk.BooleanVar(value=True)
input_enabled=tk.BooleanVar(value=args.input)
process=None
messages=queue.Queue()
panel=ttk.Frame(root,padding=18)
panel.pack(fill='both',expand=True)
ttk.Label(panel,text='CableScreen',font=('Segoe UI',20,'bold')).pack(anchor='w')
ttk.Label(panel,text='Choose how your MacBook works as a display.').pack(anchor='w',pady=(0,12))
form=ttk.Frame(panel);form.pack(fill='x')
ttk.Label(form,text='Windows network adapter').grid(row=0,column=0,sticky='w',pady=4)
adapter_menu=ttk.Combobox(form,textvariable=adapter,state='readonly')
adapter_menu.grid(row=0,column=1,sticky='ew',pady=4)
for row,(label,var) in enumerate((('Mac IPv4 address',viewer_ip),('Monitor index (optional)',monitor)),1):
    ttk.Label(form,text=label).grid(row=row,column=0,sticky='w',pady=4)
    ttk.Entry(form,textvariable=var).grid(row=row,column=1,sticky='ew',pady=4)
form.columnconfigure(1,weight=1)
ttk.Label(form,text='Display mode').grid(row=3,column=0,sticky='w')
mode_menu=ttk.Combobox(form,textvariable=mode,values=('Mirror','Existing display'),state='readonly')
mode_menu.grid(row=3,column=1,sticky='ew',pady=4)
ttk.Label(form,text='Stream resolution').grid(row=4,column=0,sticky='w',pady=4)
ttk.Combobox(form,textvariable=quality,values=['1280x800','1920x1200','2560x1600'],state='readonly').grid(row=4,column=1,sticky='ew')
options=ttk.Frame(panel)
options.pack(fill='x',pady=8)
ttk.Checkbutton(options,text='Windows audio',variable=audio_enabled).pack(side='left')
ttk.Checkbutton(options,text='Allow Mac keyboard and mouse',variable=input_enabled).pack(side='left',padx=12)
driver_status=tk.StringVar()
ttk.Label(panel,textvariable=driver_status,wraplength=620).pack(anchor='w',pady=(0,8))
buttons=ttk.Frame(panel);buttons.pack(fill='x')
log=tk.Text(panel,height=9,wrap='word',state='disabled');log.pack(fill='both',expand=True,pady=(10,0))
def write(text):
    log.configure(state='normal');log.insert('end',text);log.see('end');log.configure(state='disabled')

def refresh_adapters():
    try:
        entries = network_addresses()
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        write(f'Could not list network adapters. Try Refresh adapters. {exc}\n')
        return
    preferred = ''
    adapter_addresses.clear()
    for entry in entries:
        label = f"{entry['name']} ({entry['ip']})"
        adapter_addresses[label] = entry['ip']
        if 'p2p' in entry['description'].lower() and 'usb4' in entry['description'].lower():
            preferred = label
    adapter_menu.configure(values=list(adapter_addresses))
    if adapter.get() not in adapter_addresses:
        adapter.set(preferred or (next(iter(adapter_addresses)) if len(adapter_addresses) == 1 else ''))
    if not adapter_addresses:
        write('No active network adapters with IPv4. Connect the cable and refresh.\n')

def reader(p):
    for line in p.stdout:messages.put((p,line))
    p.wait();messages.put((p,None))
def launch(list_only=False):
    global process
    if process is not None:return
    cmd=[sys.executable,'-u',str(Path(__file__).with_name('host.py'))]
    if list_only:cmd+=['--list-monitors']
    else:
        bind_address = adapter_addresses.get(adapter.get())
        if not bind_address:
            return messagebox.showerror('Network adapter', 'Select the Windows network adapter connected to the Mac.')
        mac_address = viewer_ip.get().strip()
        if not mac_address:
            return messagebox.showerror('Mac IPv4 address', 'Enter the IPv4 address shown for the active network connection on your Mac.')
        w,h=quality.get().split('x')
        cmd+=['--bind',bind_address,'--viewer-ip',mac_address,'--width',w,'--height',h]
        if mode.get()=='Mirror':cmd+=['--mirror']
        if mode.get()=='Extend':cmd+=['--virtual-display']
        if audio_enabled.get():cmd+=['--audio']
        if input_enabled.get():cmd+=['--input']
        if mode.get()!='Extend' and monitor.get().strip():
            if not monitor.get().strip().isdigit():return messagebox.showerror('Invalid monitor','Enter a monitor index or leave blank.')
            cmd+=['--monitor',monitor.get().strip()]
    try:process=subprocess.Popen(cmd,stdout=subprocess.PIPE,stderr=subprocess.STDOUT,text=True,bufsize=1,creationflags=getattr(subprocess,'CREATE_NO_WINDOW',0))
    except OSError as e:return messagebox.showerror('Cannot start',str(e))
    write('\n'+('Listing monitors…' if list_only else 'Starting '+mode.get()+' mode…')+'\n')
    start.configure(state='disabled');listing.configure(state='disabled');stop.configure(state='normal')
    threading.Thread(target=reader,args=(process,),daemon=True).start()
def terminate():
    if process is not None and process.poll() is None:process.terminate()

def extend_desktop():
    if process is not None:
        messagebox.showinfo('Windows display', 'Stop the stream before changing the display layout.')
        return
    try:
        switch = Path(os.environ['SystemRoot']) / 'System32' / 'DisplaySwitch.exe'
        subprocess.Popen([str(switch), '/extend'], creationflags=subprocess.CREATE_NO_WINDOW)
    except OSError as exc:
        messagebox.showerror('Windows display', str(exc))
        return
    mode.set('Existing display')
    write('Windows Extend selected. Start after Windows activates the second display.\n')

def manage_driver(action):
    if process is not None:
        messagebox.showinfo('Virtual display driver', 'Stop the stream before changing the driver.')
        return
    script = Path(__file__).with_name('driver') / 'Manage-Driver.ps1'
    arguments = ['-NoProfile', '-ExecutionPolicy', 'RemoteSigned', '-File', str(script), '-Action', action]
    if action == 'Install':
        path = filedialog.askopenfilename(
            title='Select the signed CableScreen driver package',
            filetypes=[('CableScreen driver', 'CableScreenVirtualDisplay.inf')],
        )
        if not path:
            return
        arguments.extend(['-InfPath', path])
    shell_execute = ctypes.windll.shell32.ShellExecuteW
    shell_execute.argtypes = [ctypes.c_void_p, ctypes.c_wchar_p, ctypes.c_wchar_p,
                              ctypes.c_wchar_p, ctypes.c_wchar_p, ctypes.c_int]
    shell_execute.restype = ctypes.c_void_p
    powershell = Path(os.environ['SystemRoot']) / 'System32' / 'WindowsPowerShell' / 'v1.0' / 'powershell.exe'
    result = shell_execute(None, 'runas', str(powershell), subprocess.list2cmdline(arguments), None, 1)
    if not result or result <= 32:
        messagebox.showerror('Virtual display driver', 'Windows did not launch driver management.')

def refresh_driver_status():
    pnp_util = Path(os.environ['SystemRoot']) / 'System32' / 'pnputil.exe'
    try:
        result = subprocess.run(
            [str(pnp_util), '/enum-drivers'], capture_output=True, check=True,
            timeout=5, creationflags=subprocess.CREATE_NO_WINDOW,
        )
        installed = b'cablescreenvirtualdisplay.inf' in result.stdout.lower()
        driver_status.set('' if installed else 'Extend becomes available when the signed CableScreen driver is installed.')
    except (OSError, subprocess.SubprocessError):
        installed = False
        driver_status.set('Could not check the CableScreen driver. Use Settings → Check driver to retry.')
    mode_menu.configure(values=('Mirror','Extend','Existing display') if installed
                        else ('Mirror','Existing display'))
    if not installed and mode.get() == 'Extend':
        mode.set('Mirror')

menu=tk.Menu(root)
settings=tk.Menu(menu,tearoff=False)
settings.add_command(label='Extend Windows desktop',command=extend_desktop)
settings.add_separator()
settings.add_command(label='Install CableScreen driver',command=lambda:manage_driver('Install'))
settings.add_command(label='Remove CableScreen driver',command=lambda:manage_driver('Remove'))
settings.add_command(label='Check driver',command=refresh_driver_status)
menu.add_cascade(label='Settings',menu=settings)
root.configure(menu=menu)
def poll():
    global process
    while not messages.empty():
        p,line=messages.get()
        if p is not process:continue
        if line is None:
            write('Host stopped.\n');process=None
            start.configure(state='normal');listing.configure(state='normal');stop.configure(state='disabled')
        else:write(line)
    root.after(100,poll)
start=ttk.Button(buttons,text='Start',command=launch);start.pack(side='left')
stop=ttk.Button(buttons,text='Stop',command=terminate,state='disabled');stop.pack(side='left',padx=8)
listing=ttk.Button(buttons,text='List displays',command=lambda:launch(True));listing.pack(side='left')
ttk.Button(buttons,text='Refresh adapters',command=refresh_adapters).pack(side='left',padx=8)
ttk.Button(buttons,text='Copy log',command=lambda:(root.clipboard_clear(),root.clipboard_append(log.get('1.0','end-1c')))).pack(side='right')
def close():terminate();root.destroy()
root.protocol('WM_DELETE_WINDOW',close)
root.after(100,poll)
def initialize():
    refresh_adapters()
    refresh_driver_status()
    if args.start and adapter.get() and viewer_ip.get():
        launch()

root.after_idle(initialize)
root.mainloop()
