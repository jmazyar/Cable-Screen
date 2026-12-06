"""Windows playback capture and desktop input for CableScreen."""

import threading


def capture_audio(frames, stop):
    try:
        import pyaudiowpatch as pyaudio

        with pyaudio.PyAudio() as audio:
            device = audio.get_default_wasapi_loopback()
            rate = int(device['defaultSampleRate'])
            channels = int(device['maxInputChannels'])
            frames.audio_format = f'{rate},{channels}'
            packet = rate // 20
            with audio.open(format=pyaudio.paInt16, channels=channels, rate=rate,
                            input=True, input_device_index=device['index'],
                            frames_per_buffer=packet) as stream:
                while not stop.is_set():
                    frames.publish(stream.read(packet, exception_on_overflow=False))
    except Exception as exc:
        frames.fail(exc)
        print(f'Audio unavailable: {exc}', flush=True)


class DesktopInput:
    def __init__(self, desktop_frames):
        from pynput import keyboard, mouse

        self.frames = desktop_frames
        self.mouse = mouse.Controller()
        self.keyboard = keyboard.Controller()
        self.buttons = {0: mouse.Button.left, 1: mouse.Button.middle, 2: mouse.Button.right}
        self.keys = keyboard.Key
        self.lock = threading.Lock()

    def apply(self, event):
        action = event['type']
        with self.lock:
            if self.frames.error or not self.frames.sequence:
                raise ValueError('The desktop is unavailable.')
            if action in ('move', 'click', 'scroll', 'drag'):
                self.apply_pointer(action, event)
            elif action == 'key':
                self.apply_key(event)
            else:
                raise ValueError('Unknown input event.')

    def position(self, x, y):
        monitor = self.frames.monitor
        x, y = float(x), float(y)
        if not (0 <= x <= 1 and 0 <= y <= 1):
            raise ValueError('Pointer is outside the desktop.')
        return (
            monitor['left'] + round(x * (monitor['width'] - 1)),
            monitor['top'] + round(y * (monitor['height'] - 1)),
        )

    def apply_pointer(self, action, event):
        destination = self.position(event['x'], event['y'])
        if action == 'drag':
            start = self.position(event['startX'], event['startY'])
            button = self.buttons[event['button']]
            self.mouse.position = start
            self.mouse.press(button)
            try:
                self.mouse.position = destination
            finally:
                self.mouse.release(button)
            return
        self.mouse.position = destination
        if action == 'click':
            self.mouse.click(self.buttons[event['button']])
        elif action == 'scroll':
            self.mouse.scroll(max(-3, min(3, int(event['dx']))),
                              max(-3, min(3, int(event['dy']))))

    def apply_key(self, event):
        name = event['key']
        if not isinstance(name, str) or not name:
            raise ValueError('Invalid key.')
        special = {
            'ArrowLeft': 'left', 'ArrowRight': 'right', 'ArrowUp': 'up', 'ArrowDown': 'down',
            'Backspace': 'backspace', 'Delete': 'delete', 'Enter': 'enter', 'Escape': 'esc',
            'Home': 'home', 'End': 'end', 'PageUp': 'page_up', 'PageDown': 'page_down',
            'Tab': 'tab',
        }
        if len(name) == 1:
            key = name
        elif name in special or name in {f'F{i}' for i in range(1, 13)}:
            key = getattr(self.keys, special.get(name, name.lower()))
        else:
            return
        pressed = []
        try:
            for name in ('ctrl', 'alt', 'shift'):
                if event.get(name) is True:
                    modifier = getattr(self.keys, name)
                    self.keyboard.press(modifier)
                    pressed.append(modifier)
            self.keyboard.tap(key)
        finally:
            for modifier in reversed(pressed):
                self.keyboard.release(modifier)
