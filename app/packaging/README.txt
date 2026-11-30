PhonePort
=========

Mirror an iPhone on Windows and control it with the PC's mouse and keyboard.
PhonePort was called AirWindows before; only the name changed.
Source and documentation: https://github.com/ClariSortAi/phoneport

Double-click Start-PhonePort.cmd. It starts the receiver with frame access
enabled for desktop agents. Manual use needs no Python or build tools.
Allow it through Windows Firewall on your private network. On the phone,
open Control Center > Screen Mirroring and choose the receiver's name.

A first launch opens a setup guide beside the picture. It walks through
the steps below and ticks each one off as it happens. Reopen it any time
from Menu > Help > Setup guide.

For input, enable AssistiveTouch on the iPhone. Click the phone button at
the left of the button row (it reads Pair Bluetooth at first), pair the PC
from the phone's main Settings > Bluetooth screen, then click the phone
button again and choose your phone. Its dot turns green when connected.

Click inside the phone picture to control it. Click another Windows app
to return focus to the PC. Ctrl works as the phone's Command key
(Ctrl+C, Ctrl+A, Ctrl+Z, Ctrl+Space for Search). Typing and Ctrl+V take
US ASCII plus the accented letters and symbols the iPhone's U.S. keyboard
types with Option, up to 4,096 characters per paste. Emoji and other
scripts are refused. Ctrl+Shift+V pastes the phone's own clipboard.

The Home button sends Command+H and needs no setup on the phone.
Right-click inside the phone picture sends Button 2. To make it go Home
too, open AssistiveTouch > Pointer Devices > Devices > your PC >
Customize Additional Buttons, right-click the picture, then assign the
detected Button 2 to Home on the phone. Right-click outside the picture,
the Menu button or the Alt key opens the PhonePort menu.

Screenshot (F8) saves the phone's picture as a PNG in Pictures\PhonePort
and copies it to the clipboard. Record (F9) saves an MP4 with the phone's
sound in Videos\PhonePort; press it again to stop. Recordings have a
constant frame rate: the one under Video > Frame rate, 60 unless changed.
F11 is full screen. Captures made before the rename stay in
Pictures\AirWindows and Videos\AirWindows.

Starting PhonePort again brings the running window forward; it does not
open a second receiver. For Claude Code or Codex, start with FOR-AGENTS.md.
Run iosctl.exe --doctor for a read-only diagnosis and the next setup step.
Use iosctl.exe --pid PID "snapshot idle.png" to inspect an idle picture;
its reported age matters. Normal capture and input still require fresh frames.
The compiled iosctl.exe helper supplies capture, taps, typing, drags, Home
and preflight. Read app/tools/iosctl/README.md for commands and use input
only where the agent's environment permits it. Python is optional; the
older Python reader remains in app/scripts. No source checkout is required.

This folder is an unsigned build for Windows x64, made from source for
development and testing. PhonePort itself is installed from the
Microsoft Store: https://apps.microsoft.com/detail/9N62X9J9KVT8
Native control requires BLE peripheral mode and has been tested on
Windows 11. The helper uses .NET Framework 4.8. Paste, wheel input and
other adapter/iOS combinations still need live checks.

Logs and settings: %LOCALAPPDATA%\AirWindows (the folder keeps the former
name, so paired phones and settings carry over).
For connection problems, start with --debug and inspect debug.txt.
If PhonePort stops unexpectedly, it saves a crash report in the crashes
folder there and shows where it is. Nothing is uploaded.

PhonePort is GPL-3.0-or-later, without warranty. See LICENSE.txt,
THIRD-PARTY.txt and licenses/. Distribute the matching source archive and
SHA256SUMS.txt with this binary. AirPlay and iPhone are Apple trademarks;
this project is not affiliated with Apple.
