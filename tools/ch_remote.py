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
import os
import sys

import gi
gi.require_version('Gtk', '3.0')
from gi.repository import Gtk, Gdk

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
    if bluetooth:
        token = BT_KEYS.get(key)
        if token is None:
            print('no Bluetooth HID mapping for %s yet' % key)
            return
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

        self.connect('destroy', Gtk.main_quit)
        self.show_all()


if __name__ == '__main__':
    Remote('--always-on-top' in sys.argv or '-t' in sys.argv,
           '--bluetooth' in sys.argv or '-b' in sys.argv)
    Gtk.main()
