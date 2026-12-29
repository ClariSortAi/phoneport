# PhonePort

**[Get PhonePort from the Microsoft Store](https://apps.microsoft.com/detail/9N62X9J9KVT8?cid=github)**

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/jasontr)

Mirror your iPhone on Windows, then click and type in the mirrored screen using the PC's mouse and keyboard.

PhonePort (formerly AirWindows) receives video over AirPlay and sends input over Bluetooth. The phone stays wireless. You do not need an iPhone app, an ESP32 or a cable between the phone and PC. Click another Windows app and your keyboard returns to the PC.

PhonePort has been used on real iPhones (an iPhone15,2 and an iPhone16,2) for mirroring, clicking, typing and dragging, and Claude Code has driven navigation, Home and Camera workflows through the bundled helper. Testing so far used one Bluetooth adapter, so other adapters and iOS versions are still unchecked.

## Get started

**[Get PhonePort from the Microsoft Store](https://apps.microsoft.com/detail/9N62X9J9KVT8)**

Get PhonePort from the Microsoft Store. Every feature works for 72 hours from download, and the trial ends without a charge. Select View plan (View plans in 1.2.0) beside the countdown or Help > Buy PhonePort for US$4.99 per month. Monthly billing renews until canceled under Help > Manage subscription. Microsoft shows your local price at checkout. Existing lifetime purchases stay valid. Once it is installed, open PhonePort from the Start menu. The product page is [graniteai.co/PhonePort](https://graniteai.co/PhonePort), and help is at [graniteai.co/PhonePort/Support](https://graniteai.co/PhonePort/Support).

The window has one row of controls: a phone button, Home, Screenshot, Record, Full screen and Menu. A setup guide opens beside the picture on a first launch. Screenshot (F8) saves a PNG and Record (F9) saves an MP4 at a constant frame rate. It keeps working when the PC's network changes, moves sound to a new default playback device, rebuilds its picture after a graphics driver reset and saves a crash report if it stops. The [changelog](app/CHANGELOG.md) lists what was tested, what wasn't, and the known issues, along with earlier releases.

Setting this up with Claude Code or Codex? Give it [FOR-AGENTS.md](FOR-AGENTS.md). It walks through installation, pairing, a Home check and the final agent-operated test.

You need a 64-bit Windows 11 PC, an iPhone on the same reachable network, and a Bluetooth adapter that supports BLE peripheral mode. The native control path has been tested on Windows 11 with a MediaTek adapter. Mirroring also supports iPad and Mac senders; Bluetooth input has been tested with an iPhone.

The setup guide opens beside the picture. You can start it again from **Menu > Help > Setup guide**.

1. On your iPhone, open **Settings > Wi-Fi**. Join the network your PC uses. A wired PC works too. In PhonePort, click **I’m on the same network**.
2. Swipe down from the top-right corner to open Control Center. On an iPhone with a Home button, swipe up from the bottom. Tap **Screen Mirroring** (two overlapping rectangles) and choose the name shown in PhonePort. When the picture appears, you can choose **Just mirror my screen** or continue to set up control.
3. On your iPhone, open **Settings > Bluetooth**. Turn Bluetooth on and leave this screen open. On the PC, click **Pair Bluetooth**.
4. Tap your PC under **Other Devices**. If the codes match, tap **Pair** on your iPhone and click **Yes** in Windows. If the PC is missing or says Connected and the guide is still waiting, click **Continue to AssistiveTouch**.
5. On the iPhone, open **Settings > Accessibility > Touch > AssistiveTouch**. Turn on the switch at the top and stay here. Click **AssistiveTouch is on** in PhonePort.
6. Scroll down to **Pointer Devices** and tap **Devices**. If your PC is missing, tap **Bluetooth Devices** and tap your PC’s Bluetooth name. Confirm only matching codes. Once you see the PC in Devices, click **My PC is listed in Devices**.
7. Choose your iPhone in PhonePort if asked. Return to the main Settings screen on your iPhone. Use your PC mouse to click **General** in the picture. Tell the guide whether it opened.

The app remembers each Bluetooth phone you choose and the AirPlay sender it belongs to. With more than one iPhone paired, control follows whichever of them is mirroring. Run one receiver at a time. Pairing details and recovery steps are in [Native control](app/NATIVE-CONTROL.md).

## Using it

| Task | Control |
|---|---|
| Tap or select | Left-click inside the phone picture |
| Type | Click a phone text field, then type |
| Scroll a list or turn a page | Mouse wheel or trackpad, up and down or sideways. Sideways turns a Home Screen page |
| Drag a slider or move an item | Hold the left button and move. A short drag works. A long drag depends on the iOS version (see below) |
| Go Home | Home button in the toolbar (it sends Command+H) |
| Return to Windows | Click another application |
| Take a screenshot | Screenshot button or F8; saved in `Pictures\PhonePort` and copied to the clipboard |
| Record the screen | Record button or F9, and again to stop; saved as an MP4 in `Videos\PhonePort` |
| Open PhonePort settings | Menu button, the Alt key, or right-click outside the phone picture |
| Full screen | Full screen button, F11 or Alt+Enter; Escape leaves full screen |

From 1.1.0, a drag no longer scrolls a list. The wheel and the trackpad send wheel ticks, and the iPhone scrolls what is under the pointer. On iOS 26 this was seen with AssistiveTouch's Perform Touch Gestures on and off.

A short drag works. A long held drag, such as a slider pulled across or a slide-to-confirm control, depends on the iPhone's iOS version. On iOS 26 the press holds while you hold the button if Perform Touch Gestures is off; with it on, every press becomes a touch about 0.12 seconds long. On iOS 27.2.1 the iPhone lets go of a moving press about 0.3 seconds after it starts, with the switch on or off, so a long drag stops partway. Long drags are not dependable on iOS 27 in this version. On iOS 26 a long press that opens a menu does not work; on iOS 27 it was not tried. The [changelog](app/CHANGELOG.md) lists what was seen on which phone.

From 1.0.3, the Home button sends Command+H, which works as soon as the phone is paired. Right-click inside the picture sends the accessory's Button 2. To make it go Home as well, open AssistiveTouch > Pointer Devices > Devices > your PC > Customize Additional Buttons on the phone, right-click the picture in PhonePort and assign the detected Button 2 to **Home**. A drag up from the bottom edge has not been confirmed to go Home on a phone. Use the Home button.

From 1.0.3, Ctrl works as the phone's Command key: Ctrl+C, X, A, Z, F and so on, Ctrl+H for Home and Ctrl+Space for Search. Ctrl+V types the PC clipboard's text into the phone; Ctrl+Shift+V pastes the phone's own clipboard. Shift with the arrows selects, Ctrl+Left and Ctrl+Right move by word, Ctrl+Backspace deletes a word, and Home and End go to the start and end of the line. Typing and pasting take US ASCII plus the accented letters and symbols the iPhone's U.S. keyboard types with Option (é, ñ, ü, ç, curly quotes, dashes, € and others), up to 4,096 characters per paste. Emoji and other scripts are refused, and the status bar names the character that stopped the text. The iPhone's hardware keyboard layout must be U.S. On 2026-11-30 these shortcuts and characters were sent to an iPhone 11 and did what this paragraph says. The [changelog](app/CHANGELOG.md) lists what was tried and what was not. Ctrl+V of a long PC clipboard and the 1.1.0 wheel scrolling from a real PC wheel still need separate live checks. Input goes only to the selected phone when more than one is paired. PhonePort was tried with two iPhones paired at once; [Native control](app/NATIVE-CONTROL.md#verification-and-troubleshooting) lists what was seen and the two cases still untested.

## Using a desktop agent

An agent operates the same window you do. It reads the phone image and sends desktop mouse and keyboard input inside the picture. The phone's controls are pixels, so browser selectors and Windows accessibility element lookup cannot identify them.

[The operating guide](app/CLAUDE-CONTROL.md) covers focus, coordinates, frame capture and failure diagnosis. The Start menu entry and the `phoneport --frames` command enable `--frames`, which supplies native-resolution images to programs running as the same Windows user. It is read-only; input goes through the PhonePort window. The bundled `iosctl` command supplies command-line capture, taps, typing, drags, Home and preflight. From 1.0.2 its input reaches the window in the background, so an agent can drive the phone while you work in another program. Use it where your agent environment permits desktop input through a local CLI, or use a supported desktop tool. Python is optional.

From 1.0.2, an agent host that speaks the Model Context Protocol can use the phone as tools: register `iosctl --mcp` with the host. [The iosctl guide](app/tools/iosctl/README.md#mcp-server) lists the tools and the setup line.

From 1.1.0, PhonePort can also show your iPhone's notifications in a panel beside the picture, and let an agent read the same text through `iosctl --notifications`. Both switches are off until you turn them on in the Receiver menu, the iPhone asks once, and nothing is installed on the phone. See [iPhone notifications](app/NOTIFICATIONS.md).

Start with [the iosctl guide](app/tools/iosctl/README.md). The helper uses the selected receiver's actual dimensions, checks input results, releases held buttons on failure and never retries a click automatically. [The Claude Code review](docs/CLAUDE-CODE-REVIEW.md) records what was integrated and what still needs a device test. Personal target maps and recipients are excluded.

## Development

To build the receiver, install Visual Studio C++ Build Tools, a Windows SDK, Git, CMake and Ninja, then follow [the build guide](app/README.md#build). The first build compiles the pinned dependencies.

```powershell
# From the repository root
python -m pip install -r requirements-dev.txt
.\scripts\check.ps1
python -m pytest app/tests/test_frames.py
python scripts/check-repository.py
.\app\tools\iosctl\build.ps1
.\app\build\Release\bin\iosctl.exe --self-test
```

GitHub Actions runs the policy checks, builds the receiver and tests the frame pipe on Windows. These checks do not pair a phone or prove a physical input result. [Contributing](CONTRIBUTING.md) explains the device tests and what to include in a bug report.

The release script packages the executable, license notices, matching application and Bluetooth source, upstream library sources, and SHA-256 checksums. See [packaging instructions](app/README.md#packaging).

## Project layout

| Directory | Contents |
|---|---|
| `app` | Win32 receiver, renderer, control UI, tests and build scripts |
| `native-ble-prototype` | Shared Windows BLE HID backend and descriptor notice |
| `scripts` | Repository checks |
| `airdrop-native` | Separate, unfinished AirDrop research; not needed for mirroring or control |

AirDrop reception is not operational. Its earlier research and hardware limits remain in [the archive notes](docs/AIRDROP-ARCHIVE.md). PhonePort does not receive video links from an app's cast button. Sound from a mirroring iPhone was confirmed on a real phone on 2026-11-13. H.265 from a real device and recovery from an unexpected network drop still need testing.

## Support the project

PhonePort took a lot of time and thought to build. Getting AirPlay mirroring and Bluetooth input to work together on Windows meant plenty of testing on a real iPhone, and the AirDrop research is still unfinished. If PhonePort is useful to you, buying me a coffee helps keep the research going.

[![Buy Me a Coffee](https://img.shields.io/badge/Buy%20me%20a%20coffee-support-FFDD00?logo=buymeacoffee&logoColor=black)](https://buymeacoffee.com/jasontr)

## License

The application is GPL-3.0-or-later. It uses UxPlay, FFmpeg, OpenSSL and libplist, and an MIT-licensed absolute mouse descriptor adapted from iphone-use. See [licenses](LICENSE.md) and [third-party notices](app/THIRD-PARTY.md). AirPlay, iPhone, iPad and Mac are Apple trademarks; this project is not affiliated with Apple.
