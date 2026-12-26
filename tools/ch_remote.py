#!/usr/bin/env python3
"""CHiQ IR remote control for the emulator.

Displays the remote as a wide button strip (designed to sit below the
emulator window). Clicking a button drops the scancode byte into
/tmp/ch-ir-inject, which the emulator picks up within one 50 ms kick
tick and injects into the emulated IR decoder fifo.

Usage: ch_remote.py [--always-on-top] [--bluetooth]

In --bluetooth mode the same buttons write HID usages to the emulated
MTKRC Bluetooth remote injection file instead of using the IR decoder.
"""
import json
import os
from pathlib import Path
import sys

import gi
gi.require_version('Gtk', '3.0')
from gi.repository import Gtk, Gdk, GLib

from video_inputs import capture_devices, publish

INJECT_PATH = '/tmp/ch-ir-inject'
BT_INJECT_PATH = '/tmp/ch-bt-hid-inject'

# Scancode low bytes from the real CHiQ U43H7L remote. The emulator
# supplies the NEC customer bytes 0x40/0xbf and the inverted command byte;
# the guest-side mapping to Linux key events is done by the kernel IR
# driver / irserv.
KEYS = {
    # Low command byte of the real CHiQ U43H7L NEC scancode 0x40bfXX.
    # The emulator supplies the fixed NEC header 0x40/0xbf and the inverted
    # command byte; these values come from the complete 49-button evdev dump.
    '0': 0x00, '1': 0x01, '2': 0x02, '3': 0x03, '4': 0x04,
    '5': 0x05, '6': 0x06, '7': 0x07, '8': 0x08, '9': 0x09,
    'ok': 0x0a, 'epg': 0x0b, 'settings': 0x0f,
    'mute': 0x10, 'pmode': 0x11, 'power': 0x12,
    'source': 0x14, 'menu': 0x15, 'info': 0x16, 'list': 0x18,
    'up': 0x19, 'vol+': 0x1a, 'ch+': 0x1b, 'ii': 0x1c,
    'down': 0x1d, 'vol-': 0x1e, 'ch-': 0x1f,
    'backspace': 0x40, 'back': 0x44, 'left': 0x46, 'right': 0x47,
    'pause': 0x48,
    'red': 0x4a, 'green': 0x4b, 'yellow': 0x4c, 'blue': 0x4d,
    'forward': 0x4e, 'rewind': 0x4f, 'prime': 0x50,
    'record': 0x53, 'stop': 0x54, 'youtube': 0x55, 'next': 0x56,
    'play': 0x57, 'netflix': 0x58, 'prev': 0x59, 'smode': 0x5a,
    'usb': 0x5d, 'browser': 0x5f,
}

# Wide-strip layout: each row is a list of (label, key, width-in-columns)
ROWS = [
    [('POWER', 'power', 2), ('MUTE', 'mute', 1), ('SOURCE', 'source', 2),
     ('INFO', 'info', 1), ('MENU', 'menu', 1), ('SETTINGS', 'settings', 2),
     ('EPG', 'epg', 1), ('LIST', 'list', 1), ('P.MODE', 'pmode', 1),
     ('S.MODE', 'smode', 1), ('I/II', 'ii', 1),
     ('NETFLIX', 'netflix', 2), ('YOUTUBE', 'youtube', 2),
     ('PRIME', 'prime', 2), ('BROWSER', 'browser', 2), ('USB', 'usb', 1)],
    [('1', '1', 1), ('2', '2', 1), ('3', '3', 1), ('4', '4', 1),
     ('5', '5', 1), ('6', '6', 1), ('7', '7', 1), ('8', '8', 1),
     ('9', '9', 1), ('0', '0', 1),
     ('BSP', 'backspace', 2), ('BACK', 'back', 2)],
    [('VOL+', 'vol+', 2), ('VOL-', 'vol-', 2), ('CH+', 'ch+', 2),
     ('CH-', 'ch-', 2), ('OK', 'ok', 2),
     ('<', 'left', 1), ('^', 'up', 1), ('v', 'down', 1), ('>', 'right', 1)],
    [('RED', 'red', 2), ('GREEN', 'green', 2), ('YELLOW', 'yellow', 2),
     ('BLUE', 'blue', 2), ('PLAY', 'play', 1), ('PAUSE', 'pause', 1),
     ('STOP', 'stop', 1), ('REC', 'record', 1), ('<<', 'rewind', 1),
     ('>>', 'forward', 1), ('|<<', 'prev', 1), ('>>|', 'next', 1)],
]

COLOR_KEYS = {'red': '#cc3333', 'green': '#33aa33',
              'yellow': '#cccc33', 'blue': '#3366cc'}

# HID usages for the emulated Bluetooth keyboard/consumer-control remote.
# Keyboard usages are written as hexadecimal numbers; consumer-control
# usages use the same values prefixed with c (see hid-inject parsing in
# ch_m7322.c).
BT_KEYS = {
    'power': 'c0x30',
    'mute': 'c0xe2',
    'vol+': 'c0xe9', 'vol-': 'c0xea',
    'ch+': 'c0x9c', 'ch-': 'c0x9d',
    '1': '0x1e', '2': '0x1f', '3': '0x20', '4': '0x21', '5': '0x22',
    '6': '0x23', '7': '0x24', '8': '0x25', '9': '0x26', '0': '0x27',
    'ok': '0x28', 'exit': '0x29',
    'right': '0x4f', 'left': '0x50', 'down': '0x51', 'up': '0x52',
    'red': '0x3a', 'green': '0x3b', 'yellow': '0x3c', 'blue': '0x3d',
    'pgup': '0x4b', 'pgdn': '0x4e',
    'menu': 'c0x40', 'back': 'c0x224',
}


def inject(key, bluetooth=False):
    if bluetooth and key in BT_KEYS:
        token = BT_KEYS[key]
        path = BT_INJECT_PATH
        text = token
    else:
        path = INJECT_PATH
        text = '%02x' % KEYS[key]
    try:
        with open(path, 'w') as f:
            f.write(text)
    except OSError as exc:
        print('inject failed: %s' % exc)


VI_INJECT_PATH = '/tmp/ch-vi-inject'

# HDMI/AV stream injection controls (emulator M2 feature). These do not send
# keys: they write plug/unplug events to the emulator's video-input injection
# file, making the firmware believe a source is connected on that input.
VI_INPUTS = [('hdmi1', 'HDMI1'), ('hdmi2', 'HDMI2'), ('hdmi3', 'HDMI3'),
             ('av', 'AV')]


def vi_inject(dev, plug):
    try:
        with open(VI_INJECT_PATH, 'a') as f:
            f.write('%s %s\n' % (dev, 'plug' if plug else 'unplug'))
    except OSError as exc:
        print('vi-inject failed: %s' % exc)


class Remote(Gtk.Window):
    def __init__(self, on_top, bluetooth=False):
        super().__init__(title='CHiQ Bluetooth Remote' if bluetooth else 'CHiQ Remote')
        self.bluetooth = bluetooth
        self.set_resizable(False)
        self.set_border_width(6)
        if on_top:
            self.set_keep_above(True)

        grid = Gtk.Grid(column_spacing=4, row_spacing=4)
        self.add(grid)

        for rowi, row in enumerate(ROWS):
            col = 0
            for label, key, width in row:
                b = Gtk.Button(label=label)
                if key in COLOR_KEYS:
                    css = Gtk.CssProvider()
                    css.load_from_data(
                        ('button.colorkey%s { background: %s; color: white; }'
                         % (key, COLOR_KEYS[key])).encode())
                    b.get_style_context().add_provider(
                        css, Gtk.STYLE_PROVIDER_PRIORITY_APPLICATION)
                    b.get_style_context().add_class('colorkey%s' % key)
                b.connect('clicked', lambda _b, k=key: inject(k, self.bluetooth))
                grid.attach(b, col, rowi, width, 1)
                col += width

        # Input-injection row: toggle buttons simulating a plugged source on
        # each HDMI/AV input. The label shows the current plug state.
        sep = Gtk.Separator()
        grid.attach(sep, 0, len(ROWS), 22, 1)
        inj_label = Gtk.Label(label='Input injection (emulator)')
        grid.attach(inj_label, 0, len(ROWS) + 1, 22, 1)
        self.vi_state = {}
        self.routes = {}
        self.directory = Path(os.environ['CH_INPUT_DIR']) if os.getenv('CH_INPUT_DIR') else None
        col = 0
        for dev, label in VI_INPUTS:
            plugged = bool(os.getenv('CH_%s_SOURCE' % dev.upper()))
            self.vi_state[dev] = plugged
            b = Gtk.Button(label='%s: %s' % (label, 'IN' if plugged else 'out'))
            b.connect('clicked', self.on_vi_toggle, dev, label)
            grid.attach(b, col, len(ROWS) + 2, 4, 1)
            if self.directory:
                box = Gtk.Box(spacing=3)
                for text, action in [('File...', self.choose_file),
                                     ('Capture...', self.choose_capture)]:
                    button = Gtk.Button(label=text)
                    button.connect('clicked', action, dev)
                    box.pack_start(button, True, True, 0)
                for text, source in [('Test', 'test'), ('Clear', '')]:
                    button = Gtk.Button(label=text)
                    button.connect('clicked', self.assign, dev, source)
                    box.pack_start(button, False, False, 0)
                grid.attach(box, col, len(ROWS) + 3, 4, 1)
                status = Gtk.Label(label='No source')
                status.set_max_width_chars(28)
                status.set_ellipsize(2)
                grid.attach(status, col, len(ROWS) + 4, 4, 1)
                self.routes[dev] = (b, label, status)
            col += 4
        if self.directory:
            self.last_status = {}
            GLib.timeout_add(250, self.sync_routes)

        hid = Gtk.CheckButton(label='Bluetooth HID')
        hid.set_active(bluetooth)
        hid.set_tooltip_text('Use MTKRC for supported buttons; others use IR.')
        hid.connect('toggled', self.on_transport)
        grid.attach(hid, col, len(ROWS) + 2, 4, 1)
        pattern = Gtk.Button(label='IR pattern')
        pattern.set_tooltip_text('Toggle dfb2i through the irserv Netflix binding')
        pattern.connect('clicked', lambda _b: inject('netflix'))
        grid.attach(pattern, col + 4, len(ROWS) + 2, 2, 1)

        self.connect('destroy', Gtk.main_quit)
        self.show_all()

    def assign(self, button, dev, source):
        publish(self.directory / (dev.upper() + '.request'), source)
        self.routes[dev][2].set_text('Starting...' if source else 'Disconnecting...')
        self.last_status.pop(dev, None)

    def choose_file(self, button, dev):
        dialog = Gtk.FileChooserNative.new('Video for ' + dev.upper(), self,
                                          Gtk.FileChooserAction.OPEN, 'Play', 'Cancel')
        if dialog.run() == Gtk.ResponseType.ACCEPT:
            self.assign(button, dev, dialog.get_filename())
        dialog.destroy()

    def choose_capture(self, button, dev):
        menu = Gtk.Menu()
        for path, name in capture_devices():
            item = Gtk.MenuItem(label=f'{name} ({path})')
            item.connect('activate', self.assign, dev, path)
            menu.append(item)
        if not menu.get_children():
            item = Gtk.MenuItem(label='No video capture device available')
            item.set_sensitive(False)
            menu.append(item)
        menu.show_all()
        self.capture_menu = menu
        menu.popup_at_widget(button, Gdk.Gravity.SOUTH_WEST, Gdk.Gravity.NORTH_WEST, None)

    def sync_routes(self):
        for dev, (button, label, status) in self.routes.items():
            path = self.directory / (dev.upper() + '.status')
            try:
                version = path.stat().st_mtime_ns
                if self.last_status.get(dev) == version:
                    continue
                source, message = json.loads(path.read_text())
            except FileNotFoundError:
                continue
            self.last_status[dev] = version
            name = 'Test pattern' if source == 'test' else Path(source).name
            status.set_text(message.strip()[:80] or name or 'No source')
            status.set_tooltip_text(message or source or None)
            if message != 'Starting...' and self.vi_state[dev] != bool(source):
                self.on_vi_toggle(button, dev, label)
        return True

    def on_transport(self, button):
        self.bluetooth = button.get_active()
        self.set_title('CHiQ Bluetooth Remote' if self.bluetooth else 'CHiQ Remote')

    def on_vi_toggle(self, button, dev, label):
        self.vi_state[dev] = not self.vi_state[dev]
        plugged = self.vi_state[dev]
        button.set_label('%s: %s' % (label, 'IN' if plugged else 'out'))
        vi_inject(dev, plugged)


if __name__ == '__main__':
    Remote('--always-on-top' in sys.argv or '-t' in sys.argv,
           '--bluetooth' in sys.argv or '-b' in sys.argv)
    Gtk.main()
