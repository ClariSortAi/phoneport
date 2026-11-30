# Native Bluetooth control

PhonePort uses the PC's BLE keyboard and mouse service to control an iPhone while AirPlay supplies the picture. No phone app, USB connection or ESP32 is required. The Microsoft Store install includes it; in a source tree, the `AirWindowsNative` target builds it into `PhonePort.exe`. Receivers older than 0.3.1 do not include this integration.

## Pair and connect

1. Start PhonePort from the Start menu or with `phoneport --frames` (a ZIP build: `AirWindowsNative.exe --frames` in 0.3.1-rc.5 and earlier) and connect the phone through Screen Mirroring.
2. Enable AssistiveTouch on the iPhone.
3. Click the phone button at the left of the button row. It reads **Pair Bluetooth** at first and changes as pairing goes on. In the phone's main Settings > Bluetooth screen, select the PC's Bluetooth name. Its name may differ from a renamed AirPlay receiver.
4. Click the phone button again and choose the phone you are mirroring. Its dot turns green when the Bluetooth and AirPlay identities match. Wait for that before sending input. You choose once for each phone.

The first launch opens a setup guide beside the picture. It follows these steps and ticks each one off when the receiver sees it happen. Reopen it from Menu > Help > Setup guide. In 0.3.1-rc.4 and earlier, steps 3 and 4 are a **Pair Bluetooth** button, a phone list and a **Connect** button, and there is no guide.

The adapter must support BLE peripheral mode. PhonePort checks this shortly after it starts; if the adapter is missing or lacks the peripheral role, the status bar and the setup guide say so before any pairing. A label saying Connected in AssistiveTouch alone does not prove that the phone subscribed to the HID reports. During the original test, pairing from the main Bluetooth settings established the encrypted link and report subscriptions.

Click inside the picture to focus it and send input. Click another Windows application to return control to the PC. A press within 16 px of the picture, in the bar beside it, snaps to the nearest phone edge, so edge swipes can start in the bar. A click further out in a bar sends nothing and leaves control on. There is no separate Enable step or required Escape sequence. **Disconnect**, in the phone button's menu, releases input and withdraws this process's BLE services.

The application remembers each chosen phone with the AirPlay sender it was chosen for, as `NativeControlPairs` in `settings.ini` in its data folder (`%LOCALAPPDATA%\AirWindows`, or for a Microsoft Store install the `data_folder` that `iosctl --doctor` prints). `NativeControlPhone` and `NativeControlSender` hold the pair used last. On later starts, it advertises for 120 seconds and selects the phone used last. While a phone is selected, publication stays active and other paired phones stay connected in the background. Run one controller process at a time.

## More than one iPhone

Choose each phone once. After that, control follows whichever of them is mirroring. To switch, start Screen Mirroring on the other iPhone. It takes over the picture, and the first phone does not have to stop mirroring. When a different iPhone starts mirroring, PhonePort lets go of the selected phone and selects the one remembered for the new sender. Bluetooth stays open, so nothing is paired or chosen again. If that phone's Bluetooth has not connected yet, the phone button reads **Waiting for iPhone…** and publication reopens for 120 seconds.

A sender that PhonePort has not seen before needs one choice from the phone button. In that list, a phone already chosen for another mirror is marked **(a different iPhone)**. If every listed phone is marked that way, the button reads **Pair this iPhone**: the phone on screen has no Bluetooth link yet, so pair it as in step 3.

Windows cannot tell which Bluetooth phone is the one mirroring, so a wrong first choice is possible. The pointer then moves on the other phone, or the status bar says the selected iPhone is asleep. Choose the right phone and PhonePort remembers the correction. An iPhone's AirPlay identity is its private Wi-Fi address. A phone that joins a different network counts as a new sender and needs choosing once more.

Each phone keeps its own state. A phone that is connected but not selected can lock, sleep or reconnect without stopping input to the selected one. If the selected phone's Bluetooth drops, PhonePort keeps the service published and selects the phone again when it returns. Input reports go only to the selected phone.

The diagnostic `--control-phone <fingerprint>` option binds the first observed AirPlay sender to that explicitly selected phone. Normal pairing uses the phone button; do not copy another machine's fingerprint or use the option on routine launches.

## Home and scrolling

From 1.0.3 the Home button sends the keyboard shortcut Command+H (Command down, H down and up, Command up, then a release of every key), which goes Home with no setup on the phone. Seen on 2026-11-30 on an iPhone 11: from Settings and from Search the phone went to the Home Screen. Other models and iOS versions were not tried. `SendHome` in `src/native_control.cpp` is the one place to switch it back to Button 2.

A right-click inside the phone picture sends an 80 ms Button 2 pulse at that position and releases there. It goes Home only after the user maps it: on the iPhone, open Settings > Accessibility > Touch > AssistiveTouch > Pointer Devices > Devices > your PC > Customize Additional Buttons, right-click the picture, then assign the detected Button 2 to **Home**. Before 1.0.3 the Home button sent the same pulse and needed this mapping. A right-click in the bars beside the picture opens the PhonePort menu, as do the Menu button and the Alt key. Neither path changes the report descriptor or the pairing.

A left-button drag scrolls a list. Mouse-wheel and vertical trackpad input accumulate to one swipe per 120 Windows wheel units, so small trackpad packets no longer each launch a full swipe. Multiple notches are preserved up to four per event. Remainders expire after 500 ms and reset on focus loss, outside-picture scrolling or picture-generation changes. This follows [Windows wheel-delta guidance](https://learn.microsoft.com/en-us/windows/win32/inputdev/wm-mousewheel). Horizontal trackpad scrolling is not implemented. A mouse drag from the bottom edge did not reliably reproduce Home; use the Home button instead.

## Text and focus

Supported text is printable US ASCII, tab and newline, and from 1.0.3 the characters the iPhone's U.S. hardware keyboard layout types with Option (`native-ble-prototype/key_strokes.h`). A dead accent is two keystrokes: Option+E, Option+`, Option+I, Option+U or Option+N, then the letter (with Shift for a capital), for á é í ó ú, à è ì ò ù, â ê î ô û, ä ë ï ö ü ÿ and ã ñ õ. Direct Option characters include ç å ø æ œ ß ¡ ¿ € £ ¥ ¢ © ® ™ ° § ¶ • … – — “ ” ‘ ’ « » ± ≠ µ π ÷ ≤ ≥. A no-break space types a space. Anything else, such as emoji, Cyrillic or CJK, is refused before any report is sent, and the status line names the character. The phone's hardware keyboard layout must be U.S.

Keys (`src/pc_keys.h`, from 1.0.3): Ctrl acts as Command for letters, digits, Space, Tab and Enter; Ctrl+Y sends Command+Shift+Z. Shift with arrows selects. Ctrl+Left/Right/Up/Down and Ctrl+Backspace/Delete send Option with the key. Home and End send Command+Left/Right; Ctrl+Home/End send Command+Up/Down. Escape (outside full screen), Delete, Page Up and Page Down pass through, and Shift combines with all of them. Ctrl+Alt is AltGr on international layouts: no shortcut is sent and its characters are typed as text. A shortcut goes as the modifier down, the key down and up, the modifier up, and a release of every key. The report descriptor is unchanged: report 1 already carried the modifier byte.

Ctrl+V or `WM_PASTE` types the PC clipboard's text and reads the clipboard only when explicitly requested while the video has focus. Paste validates the whole text, normalizes line endings and accepts at most 4,096 characters (1,024 ASCII before 1.0.3). Ctrl+Shift+V sends Command+V, the phone's own paste.

Consecutive text is batched without crossing mouse or key boundaries. A text job's deadline allows 200 ms per keystroke (two reports), never less than 30 seconds, and it sends chunks of at most four keystrokes, each through a two-second BLE lease. A 4,096-character paste can therefore take several minutes; clicking another window stops it. The queue holds 4,096 pending text characters and 32 actions; pointer and key commands expire after two seconds. Capacity, expiry or Bluetooth failure discards the remainder rather than replaying it.

Focus loss, pause, stream loss, sender change and geometry changes cancel pending actions and release held input. Resume and rotation wait for a newly decoded frame from the current generation. A static picture alone does not expire manual GUI input. Held mouse input releases after two seconds without movement or ten seconds total.

## Verification and troubleshooting

The 2026-10-30 bench observed native typing, relative movement, absolute coordinates, two absolute-button clicks and a list drag on an iPhone. The user confirmed clicking, typing and returning focus through the GUI. Claude Code's later session reports taps, list drags, Home and Camera workflows on that running build, with intermittent failures. Paste and wheel still need separate live checks. A submitted HID report is not proof of a visible result.

The receiver selects by the intended fingerprint, never by subscriber count, and the loss of the selected phone does not select another one. Preserve unrelated bonds.

On 2026-11-11 two iPhones with the same name (an iPhone15,2 and an iPhone16,2) were paired at once on a build after 0.3.1-rc.5. Both reconnected within a second of launch. The idle one locked and slept without affecting input to the selected one. A mirror from the phone that was not selected released the other phone in 0.1 s with Bluetooth left open, and after one choice from the phone button the user controlled it with the mouse. A later mirror from the same phone needed no choice. The selected phone's Bluetooth session dropped four times in half an hour, each time for about a second, and each time the receiver selected it again while the other phone stayed connected. Two cases have policy tests but no hardware result yet: a mirror from a remembered phone while a different phone is selected, and a second phone taking over a mirror that is still running.

Logs are in `debug.txt` in the same data folder; look for recent `[CONTROL]` entries and the status bar at the bottom of the window. `Mirror sender`, `Released phone` and `Reconnected saved phone` entries show a switch between phones. Repeated Ready=0/Ready=1 transitions indicate instability: stop new input, wait for a stable connection and observe the current screen before continuing.

[The agent guide](CLAUDE-CONTROL.md) gives the operating loop, coordinate mapping and capture commands. [The frame protocol](FRAME-INTERFACE.md) describes the read-only named pipe. Policy tests cover queue cancellation, text ordering and chunking, generation changes, letterbox mapping, Button 2 reports, every Option character, the PC key translation including AltGr, and the release report after every key; they do not replace a real-phone test.
