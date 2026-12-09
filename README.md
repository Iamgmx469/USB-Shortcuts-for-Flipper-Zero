# USB Shortcuts for Flipper Zero

A USB HID keyboard and mouse shortcut launcher for Flipper Zero, converted from the companion Bluetooth Shortcuts app.

## Features

- Launch editable multi-key shortcuts and sequences.
- On-screen shortcut editor with modifier keys.
- Arrow-key mode and mouse mode.
- Live on-screen keyboard for typing directly to the connected USB host.
- Media and consumer-control keys.
- USB host connection indicator.
- Plain-text shortcut configuration on the SD card.

## Controls

### Shortcut list
- Up / Down: select an item.
- OK: run selected shortcut.
- Hold OK: edit selected shortcut.
- Left: enter mouse mode.
- Right: enter arrow-key mode.
- Back (tap): send the configured Back shortcut (default ESC).
- Back (hold): exit.
- Select **USB connection** to display the connection status.
- Select **Keyboard** to open live typing mode.

### Live keyboard
- Use the D-pad to move around the on-screen keys.
- OK: type the selected key; hold OK to type it with Shift.
- Select Ctrl, Shift, Alt or Gui, then select a key to send a modified keypress.
- Hold OK on a modifier to tap that modifier on its own.
- Back (tap): Backspace; Back (hold): return to the shortcut list.
- The top line shows recent text sent. Keyboard characters use a US host layout, so some symbols differ on UK layouts.

### Arrow mode
- D-pad: send arrow keys.
- OK: Enter.
- Back (tap): configured Back key.
- Back (hold): return to shortcut list.

### Mouse mode
- D-pad: move pointer.
- OK: left click (hold to drag).
- Back (tap): right click.
- Back (hold): return to shortcut list.

### Editor
- OK: add selected key.
- Modifier keys can be toggled before adding a key.
- Back: undo.
- Hold Back: save, rename, delete, or discard.

## Configuration

On first run, the app creates:

`/ext/apps_data/usb_shortcuts/shortcuts.txt`

The sample `shortcuts.txt` in this repository can be copied to that location and edited as plain text.

Format: `Name|STEP STEP ...`

Example: `Task Manager|CTRL+SHIFT+ESC`

## USB behaviour

When launched, the app switches the Flipper Zero USB interface to USB HID and restores the previous USB interface when it exits. Connect the Flipper to the target device with a data-capable USB cable. Bluetooth is not used.

## Build

The GitHub Actions workflow builds the FAP for Unleashed firmware (default SDK release `unlshd-097`). The resulting `.fap` is uploaded as a workflow artifact.
