# PhonePort application

PhonePort (formerly AirWindows) displays an iPhone, iPad or Mac screen in a Windows window. The native control build also sends mouse and keyboard input to a paired iPhone over Bluetooth. PhonePort is installed from the [Microsoft Store](https://apps.microsoft.com/detail/9N62X9J9KVT8); this guide is for contributors who build and test it. See the [repository overview](https://github.com/ClariSortAi/phoneport) for setup and current test limits.

The application is a single executable. It uses UxPlay for AirPlay, FFmpeg for decoding, Direct3D 11 for video and WASAPI for audio. The Windows mDNS responder advertises on active physical Ethernet and Wi-Fi interfaces.

## Build

Use 64-bit Windows and Visual Studio Build Tools 2019 or later with the C++ workload and Windows SDK. Git, CMake 3.20 or later and Ninja must be available. Allow several GB for dependencies and build output. The native BLE path has been tested on Windows 11; adapter support for BLE peripheral mode is required for input.

From this `app` directory:

```powershell
.\scripts\bootstrap.ps1
.\scripts\build.ps1 -Target AirWindowsNative
.\build\Release\bin\PhonePort.exe --frames
```

Bootstrap fetches pinned UxPlay and vcpkg commits into this directory. The first build compiles OpenSSL, libplist and FFmpeg from source. Later builds reuse the results. The build scripts load the MSVC x64 environment and use Ninja; dependencies are not installed system-wide.

Keep the sibling `native-ble-prototype` directory beside `app`. The `AirWindowsNative` target writes `PhonePort.exe`, the program that ships. The `AirWindows` target compiles the same source into `AirWindows.exe` under the old name; nothing ships it. Both targets keep their names so existing build commands still work.

The vcpkg commit in `scripts/bootstrap.ps1` pins library versions. `vcpkg-ports/ffmpeg` enables H.264, H.265, AAC and ALAC decoding with D3D11VA acceleration. A custom CMake invocation must use the `x64-windows-static` triplet and the pinned vcpkg toolchain.

## Run and configure

The Store install brings Windows Firewall rules for private and domain networks; a build run from its folder asks Windows the first time it listens. If Windows treats a connected network as Public, the idle screen and the setup guide say so and open the Settings page where it can be set to Private. Open Control Center > Screen Mirroring on the sender and choose the name shown in the receiver. See [Native control](NATIVE-CONTROL.md) to pair the Bluetooth input connection.

PhonePort follows the PC's network connections while it runs. When Wi-Fi reconnects, a cable is plugged in or the address changes, discovery joins that network within a few seconds, and the receiver can be started before any network is up. Discovery uses each active physical interface and returns that interface's address to queries on its network. Wi-Fi and Ethernet may use different firewall profiles.

Starting PhonePort while it is already running brings the running window forward instead of opening a second receiver. If the new launch asked for `--frames`, the running receiver turns frame access on.

The window has one row of buttons above the picture and a status bar below it. From the left: the phone button (pair Bluetooth, choose a phone, disconnect), then Home, Screenshot, Record, Full screen and Menu. In a narrow window the middle buttons keep only their icons.

| Action | Control |
|---|---|
| Screenshot | Screenshot button or F8. Saves the phone's picture at its own size as a PNG in `Pictures\PhonePort` and copies it to the clipboard |
| Record | Record button or F9; press again to stop. Saves an MP4 (H.264 video at a constant frame rate, AAC sound) in `Videos\PhonePort`. A new file starts if the phone rotates |
| Full screen | Full screen button, F11 or Alt+Enter; Escape leaves. The buttons and status bar hide while it is on |
| Menu | Menu button, the Alt key, or a right-click outside the picture |
| Setup guide | Opens beside the picture on a first launch; Help > Setup guide brings it back |
| Rename AirPlay receiver | Receiver > Rename |
| Offered resolution and frame rate | Video > Resolution and Video > Frame rate |
| Hardware/software decoding | Video > Decoder |
| Fit window to picture | View > Fit window to video; leaves room for the buttons and status bar |
| Video statistics | View > Stream details in status bar |
| iPhone notifications | Receiver > Show iPhone notifications, Let agents read notifications and Notification apps (both greyed out while Show is off); View > Notifications panel. The panel lists newest first by the phone's time; a click on one offers Open <app> on the iPhone and Copy text. See [iPhone notifications](NOTIFICATIONS.md) |

Rename, Resolution, Frame rate, Decoder and the H.265 setting restart the AirPlay service, which ends a session in progress. The idle screen then says so; start Screen Mirroring again.

Recording uses the H.264 and AAC encoders that come with Windows. It encodes on the GPU when the PC has a hardware encoder. A recording has a constant frame rate: the one set under Video > Frame rate, 60 unless changed. A phone sends a picture only when its screen changes, so the recorder repeats the last picture until the next one arrives. Every frame in the file is then the same length, which video editors expect. A file is complete only after Record is pressed again or PhonePort is closed normally. Screenshots and recordings made before the rename stay in `Pictures\AirWindows` and `Videos\AirWindows`. Windows N editions need the Media Feature Pack for recording; everything else works without it.

The Microsoft Store install keeps its settings (`settings.ini`) and log (`debug.txt`) in its own folder, `%LOCALAPPDATA%\Packages\<package name>\LocalState`. Its first start copies `settings.ini` from `%LOCALAPPDATA%\AirWindows`, so phones paired with a ZIP build (0.3.1-rc.5 and earlier) carry over. A build run from its folder uses `%LOCALAPPDATA%\AirWindows` itself; that folder keeps the program's former name. Receiver > Open log folder opens the folder in use, and `iosctl --doctor` prints it as `data_folder`. At 4 MB the log is renamed `debug.old.txt` and a new one starts. If PhonePort stops unexpectedly, it saves a crash report in the `crashes` folder there, keeps the five newest and shows a message with the location. Reports stay on the PC unless you send one. The window reopens where you left it. Help > PhonePort support opens the support page.

| Option | Purpose |
|---|---|
| `--debug` | Include detailed protocol messages |
| `--frames` | Enable same-user decoded-image access; see [Frame interface](FRAME-INTERFACE.md) |
| `--decoder auto\|hardware\|software` | Override decoding mode for this run |
| `--capture-dir <folder>` | Save screenshots and recordings in this folder instead of Pictures and Videos |
| `--selftest-video <file>` | Feed an H.264/H.265 Annex-B file through the video pipeline |
| `--selftest-audio` | Open the AAC-ELD, AAC-LC and ALAC decoders with AirPlay parameters |
| `--selftest-tone` | Play a one-second output test tone |
| `--selftest-audio-switch` | Silently report a new default playback device and log the stream moving to it |
| `--selftest-device-loss <seconds>` | Report the graphics device lost after this long, to exercise recovery |
| `--selftest-crash access\|terminate` | Fail on purpose, to exercise the crash report |
| `--selftest-screenshot` | With `--selftest-video`: save one screenshot once the picture is up (not copied to the clipboard) |
| `--selftest-record <seconds>` | With `--selftest-video`: record for this long once the picture is up |
| `--selftest-menu` | Write the menu's labels, check marks and grey-outs to the log when command 41200 is posted to the window. In a self-test, Open log folder, the screenshot and recording folders, Open network settings, Help > PhonePort support and the other support links then write their target to the log instead of opening it. Command 41203 makes the one-time "Phone connected" status bar line due |
| `--selftest-license <trial:N\|expired\|overdue\|licensed>` | Use preview for 72 hours, monthly for a subscriber, or lapsed for expired access. Simulate the Microsoft Store license answer (no Store call, nothing saved). `overdue` is a trial the Store still calls active after its end date; it locks. With `trial:N`, command 41201 ends the trial while the window is open. `store` asks the real Store, read-only, in a packaged run |
| `--selftest-bluetooth none\|no-peripheral\|ready\|probe` | Simulate the launch check of the Bluetooth adapter; `probe` runs the real check. Without it, self-tests skip the check |
| `--selftest-network public\|private\|mixed\|public-allowed\|unknown` | Simulate the Windows network types and the firewall's answer: all Public and blocked, all Private, one Private and the rest Public, Public with an allow rule, or Public with the firewall unreadable |
| `--selftest-notifications sample\|empty\|consent` | Turn both notification switches on for this run with sample notifications and no Bluetooth reader; read them with `iosctl --notifications`. Nothing is saved, and the explanation dialog is skipped (no other run skips it) |
| `--exit-after <seconds>` | Exit after a bounded run; a failure then saves its report without a dialog |

H.265 is offered only when the GPU can decode it; otherwise the sender uses H.264. If the graphics device is reset or removed, by a driver update for example, the session ends and the receiver rebuilds its video path. Start Screen Mirroring again to continue. Video is drawn after decoding. Audio uses a roughly 60-80 ms buffer and can trail the picture. It plays on Windows' default playback device and moves when that changes, for example when headphones are plugged in. Sound from a mirroring iPhone was confirmed on 2026-11-13. H.265 decodes on the GPU and in software with a test clip, but no phone has sent H.265 to it yet. Recovery from an unexpected network drop remains untested. Video-link casting, an audio-only now-playing display and additional languages are not implemented.

## Checks

From the repository root, install `requirements-dev.txt`, run `scripts/check.ps1`, then `python -m pytest app/tests/test_frames.py` and `python scripts/check-repository.py`.

From `app`, run the frame and network checks locally.

```powershell
.\scripts\build.ps1 -Target FrameServerCheck
.\build\Release\bin\FrameServerCheck.exe
.\scripts\build.ps1 -Target MdnsRefreshCheck
.\build\Release\bin\MdnsRefreshCheck.exe
.\scripts\build.ps1 -Target AirPlayTimingCheck
.\build\Release\bin\AirPlayTimingCheck.exe
```

`MdnsRefreshCheck` scripts an adapter that appears, changes address and disappears on the loopback interface, and asks the responder for the AirPlay service after each step. It does not touch a real adapter.

`AirPlayTimingCheck` checks the Windows clock frequency in a new AirPlay session and receives two UDP packets on each of the IPv4 and IPv6 loopback addresses. It needs no phone.

Protocol checks require a running receiver. Read its port and name from the log:

```powershell
python .\tests\protocol_check.py --port <port> --name <receiver-name>
python .\tests\mdns_interfaces_check.py --port <port> <local-ip> [<local-ip> ...]
```

These checks cover discovery, `/info`, pair setup/verification and the first FairPlay phase. They do not prove discovery from another device. The frame tests cover lifecycle, geometry and freshness. The native policy checks exercise input ordering, cancellation and report construction without publishing Bluetooth services.

For video self-tests, feed an Annex-B clip through `--selftest-video`. The log records decode counts and whether the GPU was used. Add `--selftest-screenshot`, `--selftest-record 4` and `--capture-dir <folder>` to exercise capture on the same clip; the log names each file written.

`RecorderCheck` (`.\scripts\build.ps1 -Target RecorderCheck`) tests the recorder on its own with generated pictures and a tone, then reads the MP4 files back. It pushes pictures at the file's rate in bunches of four, at half of it, at twice it and not at all, and checks each time that every frame sits in its place and that no bunched picture is lost. It needs the Windows H.264 encoder and runs in real time, so it is not part of CI. For a real phone, use [the agent guide's observation loop](CLAUDE-CONTROL.md) and record the visible result of each action.

## Packaging

PhonePort ships through the Microsoft Store. `scripts/package-msix.ps1` builds the Store package; the MSIX runbook in the repository, `app/packaging/msix/README.md`, has the steps and `AGENTS.md` the exact release command. The Store package's `SOURCE.txt` names where the matching source is published.

`scripts/package.ps1` builds the ZIP layout that CI checks and the source archive that goes with a release. After building, use a new output directory:

```powershell
.\scripts\package.ps1 -Release -OutDir .\dist\<new dir>
```

This creates the runnable `PhonePort` folder, `PhonePort-<version>-win-x64.zip`, a matching `PhonePort-<version>-source.zip`, and `SHA256SUMS.txt`. Releases up to 0.3.1-rc.5 were published on GitHub as `AirWindows-<version>-...`. Their Windows ZIPs were removed from the GitHub Releases page on 2026-12-05; their source archives and checksum files remain. 1.0.0 and later are not published as a ZIP. It also writes `PhonePort-<version>-symbols.zip`, the debug symbols for that build. Keep it with the release: a crash report can only be read with the symbols of the exact build that wrote it. The symbols are not part of the download. Existing package outputs are never overwritten. The Windows ZIP includes the launcher, compiled `iosctl` helper, agent guides, optional Python reader, GPL and dependency notices. Building the receiver also builds the helper with the .NET Framework C# compiler. Both executable versions must match before packaging.

The source archive contains `app`, its sibling Bluetooth backend, UxPlay, and the upstream FFmpeg, OpenSSL and libplist source archives with the relevant ports. Those archives must be present in vcpkg's downloads directory. Publish the matching source and checksums with any binary. The separate AirDrop research is not bundled.

## Source map

| Source | Responsibility |
|---|---|
| `third_party/UxPlay/lib` | AirPlay pairing, FairPlay and streams; fetched by bootstrap |
| `src/mdnsd_win.c` | Discovery on active Windows interfaces |
| `src/airplay_server.cpp`, `src/media_sink.h` | Server callbacks and media interface |
| `src/video_pipeline.cpp`, `src/frame_server.cpp` | Decode/render and optional frame export |
| `src/audio_pipeline.cpp` | Decode, resample and WASAPI output |
| `src/main.cpp`, `src/settings.cpp` | Window, commands, input routing and settings |
| `src/ui.cpp`, `src/guide.cpp` | Colours, fonts and button drawing; the setup guide panel |
| `src/capture.cpp`, `src/recorder.cpp` | PNG screenshots; MP4 recording through Media Foundation |
| `src/app-icon.svg`, `src/app-icon-small.svg` | Icon drawings; `scripts/make-icon.py` renders them into `src/app.ico` (needs Inkscape) |
| `src/log.cpp`, `src/crash.cpp` | Log file and crash reports |
| `src/native_control.cpp`, `src/control_queue.h`, `src/backend_status.h` | Phone identity, focus and action queue; the Bluetooth state line for the log |
| `src/pc_keys.h`, `../native-ble-prototype/key_strokes.h` | What a PC key means on the iPhone; the keystrokes for each character |
| `../native-ble-prototype` | Windows BLE HID backend |

`compat/msvc` supplies POSIX compatibility for UxPlay without editing its source. Its mutex shim uses zero-initializable SRW locks because UxPlay can lock a mutex without explicitly initializing it.

The application is GPL-3.0-or-later. See [LICENSE](LICENSE) and [THIRD-PARTY.md](THIRD-PARTY.md). AirPlay, iPhone, iPad and Mac are Apple trademarks; this project is not affiliated with Apple.
