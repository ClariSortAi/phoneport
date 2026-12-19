# Working with PhonePort

PhonePort was called AirWindows until 0.3.1-rc.5. Some identifiers keep the old name on purpose; see [Kept names](#kept-names-do-not-rename) before renaming anything.

For a new installation, follow [FOR-AGENTS.md](FOR-AGENTS.md). It covers download, pairing, Home, frame capture and the final agent-operated test. Handle PC work and ask the user for one phone action at a time.

For an existing setup, read [the operating guide](app/CLAUDE-CONTROL.md). Reuse the intended receiver, observe the current screen, act once and verify the result. Follow your desktop tool's restrictions. Keep phone captures and device identifiers in a local, untracked folder.

The package includes `iosctl.exe`. Read [its guide](app/tools/iosctl/README.md) for commands, coordinates and exit codes. Use input commands only where local CLI-based desktop automation is permitted. Observation commands use the phone-only frame pipe and do not take focus. From 1.0.2, input commands do not take focus either: they reach the PhonePort window in the background, and `--foreground` selects the earlier behavior. Python is optional. From 1.0.2, `iosctl --mcp` serves the same observation and input to an MCP host as `phoneport_` tools; the same permission rule applies to its input tools.

Start troubleshooting with `iosctl --doctor`; it sends no input. `snapshot` is a standalone retained-image inspection command. Its output cannot verify an action or replace the fresh observation required for input. Check affected guides, both frame clients, tests and release contents when changing these contracts.

## Changing this repository

In a source checkout, run these before pushing (CI runs the same on Windows):

- `./scripts/check.ps1` (C++ policy checks; needs Visual Studio Build Tools)
- `python -m pytest app/tests/test_frames.py`
- `python scripts/check-repository.py`
- `./app/tools/iosctl/build.ps1`, then `./app/build/Release/bin/iosctl.exe --self-test`
- For receiver or backend changes: `./app/scripts/build.ps1 -Target AirWindowsNative` (writes `PhonePort.exe`), `-Target FrameServerCheck`, `-Target NotificationServerCheck` and `-Target MdnsRefreshCheck`, then run `./app/build/Release/bin/FrameServerCheck.exe`, `./app/build/Release/bin/NotificationServerCheck.exe` and `./app/build/Release/bin/MdnsRefreshCheck.exe`
- For changes to iPhone notifications (see [the guide](app/NOTIFICATIONS.md)): run `./scripts/check.ps1`, which builds and runs `AncsProtocolCheck` from `native-ble-prototype/test_ancs_protocol.cpp`. Build and run `NotificationServerCheck` as above: it serves the pipe from a sample store on a real pipe, with no Bluetooth and no window. Run `./app/tools/iosctl/build.ps1` and `iosctl.exe --self-test`, which covers the tool, its arguments and a fake pipe. Then run the receiver with `--selftest-notifications sample` and read it with `iosctl --notifications --pid <pid>` (see `.claude/skills/run-airwindows/SKILL.md`). Sources:
  - `native-ble-prototype/ancs_protocol.h`, `ancs_session_logic.h`, `notification_store.h`, `ancs_client.h` and `ancs_client.cpp`: the Apple notification service, its parser, the in-memory store and the reader
  - `app/src/notification_wire.h`, `notification_server.h` and `notification_server.cpp`: the pipe and its JSON
  - `app/src/notification_panel.h` and `notification_panel.cpp`: the panel (ordered by the phone's time; a click opens a menu with Open and Copy text), and in `app/src/main.cpp` the Open sequence (`StartOpenApp`, `OnOpenAppTimer`, command 41022)
  - `app/tools/iosctl/Notifications.cs`: `iosctl --notifications` and the MCP tool
  - `app/tests/notification_server_check.cpp`
- For changes to scrolling or held drags (`app/src/control_queue.h` `TicksFor`, `app/src/native_control.cpp`, `native-ble-prototype/native_hid_backend.cpp` `Wheel` and `Pointer`, the wheel handlers in `app/src/main.cpp`, `app/tools/iosctl/Desktop.cs` `Flick`, `Page` and `TakesWheel`): run `./scripts/check.ps1` (`ControlPolicyCheck`), `./app/tools/iosctl/build.ps1` and `iosctl.exe --self-test`. Keep these rules:
  - Scrolling is HID wheel ticks (vertical) and AC pan ticks (horizontal) on the relative report (report ID 2: buttons, dx, dy, wheel, pan), after a hover at the point on the absolute report (ID 3). One vertical notch is 3 wheel ticks, one horizontal notch is 8 pan ticks. Wheel byte -1 moves content down (a PC wheel turned up). `kPanRightSign` (+1) in `control_queue.h` was confirmed on an iPhone 15 Pro Max, iOS 27.2.1, on 2026-12-10: `page right` showed the next Home Screen page. Do not flip it.
  - A drag never scrolls a list. A press goes on the absolute report with button 1 (`Pointer()`): iOS ignores every button on the relative report. Do not add a drag-based scroll back, and do not change `Pointer()`'s press path without a phone.
  - Held drags depend on the iOS version. iOS 26: the press holds only with Perform Touch Gestures off; with it on, every press is a touch about 0.12 s long. iOS 27.2.1: a moving press is released about 0.3 s after the press, with the switch on or off; a still press stays down. A short drag works on both. Never write that long drags or slide-to-confirm work on iOS 27, and never tell the user to turn Perform Touch Gestures off as a setup step.
  - Contract with `iosctl`: `WM_APP + 40` (`0x8028`) wParam 6, lParam 0 sends no input and answers `0x50503057` from 1.1.0 (older receivers answer 0). `iosctl` then posts `WM_MOUSEWHEEL` (`0x020A`) or `WM_MOUSEHWHEEL` (`0x020E`) to the video window, one notch per message, 120 ms apart, delta in the high word of wParam, screen coordinates in lParam. Without the answer, `flick` and `page` keep the old drag. Change both sides together.
  - At most two scroll actions wait in the control queue, in any mix of directions. Notches for the same direction at the same point merge into one action: up to 6 vertical or 2 horizontal notches each. A notch past that is dropped and logged.
- For changes to Microsoft Store licensing (`app/src/license_state.*`, `app/src/store_license.*`, `app/src/rating.h`, `app/src/iosctl_reply.h`, `app/src/help_link.h`, the unlock panel, Help > Buy PhonePort, Help > Rate PhonePort): `./app/scripts/build.ps1 -Target LicenseCheck`, then run `./app/build/Release/bin/LicenseCheck.exe`. Check each UI state with `--selftest-license trial:<1-365>`, `expired`, `overdue` or `licensed`: it simulates the Store's answer for that run only, makes no Store call and saves nothing. Without it, only a packaged (MSIX) run asks the Store; source builds and the ZIP never do.
- For changes to `app/src/recorder.cpp`: `./app/scripts/build.ps1 -Target RecorderCheck`, then run `./app/build/Release/bin/RecorderCheck.exe` (local only; CI does not run it). It prints `SKIP` and exits 0 on a PC without an H.264 encoder.
- For window, capture or menu changes: run the receiver on a clip with `--selftest-video <clip.h264> --selftest-screenshot --selftest-record 4 --capture-dir <new folder> --exit-after 10` and check the `[CAPTURE]` and `[RECORD]` log lines and the two files. Make a clip with `ffmpeg -f lavfi -i testsrc2=size=1170x2532:rate=30 -t 2 -c:v libx264 -pix_fmt yuv420p -bsf:v h264_mp4toannexb -f h264 clip.h264`.
- When the icon drawing changes: edit `app/src/app-icon.svg` and `app/src/app-icon-small.svg`, run `python app/scripts/make-icon.py` (needs Inkscape 1.x), then touch `app/src/app.rc` so the next build embeds the new `app.ico`.
- When the icon drawing changes, also run `python app/scripts/make-store-assets.py` (needs Inkscape 1.x and Pillow) and commit `app/packaging/msix/Assets/`.
- Store package for a release (see [Releases](#releases)). For local tests use the default dev identity with `-AllowZeroMajor` and `-Register`. Runbook: `app/packaging/msix/README.md`.
- For manifest or packaging changes: run `./app/packaging/msix/probe/run-probe.ps1` (needs Developer Mode and Build Tools; add `-Bluetooth` only when no receiver is running). Then do a `-Register` dry run and `./app/scripts/package-msix.ps1 -Unregister`.
- For changes to the data folder, the setup guide, the network or Bluetooth checks: check them packaged too. Build `-Config RelWithDebInfo`, run `./app/scripts/package-msix.ps1 -ExePath app\build\RelWithDebInfo\bin\PhonePort.exe -IosctlPath app\build\RelWithDebInfo\bin\iosctl.exe -AllowZeroMajor -OutDir app\dist\<new dir> -Register`, drive it with `driver.ps1 launch ... -Packaged` (see `.claude/skills/run-airwindows/SKILL.md`), then `./app/scripts/package-msix.ps1 -Unregister`.
- Self-test flags for these states (each makes the run a self-test; none is saved):
  - `--selftest-bluetooth none|no-peripheral|ready` simulates the launch check of the Bluetooth adapter; `probe` runs the real, read-only check. Without the flag a self-test skips the check.
  - `--selftest-notifications sample|empty|consent` turns both notification switches on for that run with no Bluetooth reader and starts the pipe. `sample` fills the store with sample notifications (one removed), `empty` leaves it empty, `consent` sets the state `consent_needed`. Command 41204 (`driver.ps1 cmd notify`) posts one more sample. Nothing is saved. Only this flag skips the explanation dialog: every other run shows it, other self-tests included. Every sample text carries `ZQXSAMPLE`: after a run, `driver.ps1 log 'ZQXSAMPLE'` must print nothing.
  - `--selftest-network public|private|mixed|public-allowed|unknown` simulates the network types and the firewall answer: `public` every network Public and blocked (hard warning, step 1 unfinished), `private` every network Private and allowed, `mixed` one Private and allowed and the rest Public and blocked (conditional note), `public-allowed` Public but an allow rule covers it (no notice), `unknown` Public with the firewall unreadable (conditional note).
  - `overdue` is what the Store was seen to answer on 2026-11-30: active, trial, end date passed. PhonePort locks a trial one hour after its end date whatever the Store's active flag says (`kTrialGrace` in `app/src/license_state.h`). Do not make the lock wait for the Store's flag again.
  - Closing PhonePort abandons the Store objects without releasing them and waits at most 3 s for the license thread (`store_license.cpp`). Do not add an unsubscribe or a release at close: 1.0.2 hung there inside the Store library and could not be opened again.
  - `--selftest-license store` asks the real Store, read-only, in a packaged self-test. Do not post Buy in that mode: it opens the real purchase dialog.
  - With `--selftest-license <trial:N>`, posting command 41201 (`driver.ps1 cmd expire`) ends the simulated trial while the receiver runs; `cmd buy` then unlocks it.
  - `--selftest-rating 0|1|2|3|shown` starts the rating line's state from that value (mirror sessions with Bluetooth control used, or already shown) instead of `RateControlSessions`/`RateNudgeShown` in `settings.ini`. Combine it with `--selftest-license trial:<N>` or `licensed`: Help > Rate PhonePort… appears, and `3` makes the one-time status bar line due. The line shows only while the PhonePort window is the foreground window; until then the log says `[RATING] the one-time line is due; it waits until the PhonePort window is in front`. In any self-test, Rate PhonePort (`driver.ps1 cmd rate`) only logs `[RATING] self-test: no Store call`; it never opens the Store's rating dialog or review page.
  - With `--selftest-menu`, posting command 41203 (`driver.ps1 cmd 41203`) makes the one-time "Phone connected. Open the agent quick start." status bar line due, as after the first control of a phone. Like the rating line, it shows only while the PhonePort window is the foreground window. `ConnectedLinkShown` is not saved. In such a self-test, the support links log `[SELFTEST] would open the support page: <address>` instead of opening a browser.
- Do not start a non-self-test receiver while a connected network is Public: it opens the network listener, and Windows shows a firewall prompt (unpackaged always, packaged on Public networks).

Rules:

- Log rule for iPhone notifications: no log line, in any file, holds a notification's text, app name or app id, date or device id. Log counts, state names, status names, HRESULTs and the 16-character phone fingerprint only. Never log the raw device id. Every caught error is logged, never swallowed. `scripts/check-repository.py` checks files named `ancs_*`, `notification_*` and `Notifications.cs`, and the shared files this feature edits (`main.cpp`, `native_control.cpp`, `native_hid_backend.cpp`, `settings.cpp`, `Mcp.cs`, `Program.cs`), for log and diagnostic output calls that name notification fields or the variables that hold notification text, such as `appId`, `appName`, `title`, `subtitle`, `message`, `phoneDate` or `uid`. It checks the feature's own files for empty `catch` blocks.
- This file, `CLAUDE.md`, `FOR-AGENTS.md` and the `app/*.md` guides ship byte-for-byte in the Windows package. Keep links relative and valid in that layout; after packaging, `python scripts/check-package.py <outdir>` verifies them.
- `check-repository.py` rejects user-profile paths, local repository paths and device identifiers in docs and source. Use `$env:USERPROFILE` or placeholders.
- The version lives in `app/CMakeLists.txt` (`project(... VERSION)` and `AIRWINDOWS_VERSION_SUFFIX`). See [Releases](#releases) for a version bump.
- `./app/scripts/package.ps1 -Release -OutDir <new dir>` builds the ZIP layout (CI checks it; it is not published from 1.0.0 on), `PhonePort-<version>-source.zip` and `PhonePort-<version>-symbols.zip`. It never overwrites existing output. Keep the symbols with the release to read crash reports.
- Update step-aside for `iosctl --mcp` (`app/tools/iosctl/UpdateWatch.cs`, the Serve loop in `Mcp.cs`): Windows will not install a Store update while any program of the package runs, so an idle server must be able to exit. Do not make it restart itself, hold the package, ignore the update events or close during a request. It exits with code 0, and its last line on standard error says why. Agent hosts must reconnect it (Claude Code's documentation: `claude -p` restarts it on the next tool call, an interactive session needs `/mcp`). Without package identity (source build, ZIP, self-test) it must never touch the package catalog. Keep it C# 5 with no empty `catch`, and keep the log lines free of private text. See [the iosctl guide](app/tools/iosctl/README.md#updates).
- Test the step-aside only with a locally registered development package (see `app/packaging/msix/README.md`, "Updates while iosctl is running"). Never register the real Store identity.
- Close a running receiver before a manual receiver test. A second launch hands over to the running receiver and exits. Runs with `--selftest-video`, `--selftest-audio`, `--selftest-tone`, `--selftest-crash`, `--selftest-license`, `--selftest-rating`, `--selftest-bluetooth`, `--selftest-network` or `--selftest-notifications` are exempt and do not advertise.
- Data folder (`settings.ini`, `debug.txt`, `crashes\`): unpackaged `%LOCALAPPDATA%\AirWindows`; a Store (MSIX) install uses `%LOCALAPPDATA%\Packages\<PackageFamilyName>\LocalState`, and its first run copies `settings.ini` from `%LOCALAPPDATA%\AirWindows`. `iosctl --doctor` prints `data_folder` for the running receiver; `python app/scripts/observe-phone.py --pid <pid> --data-folder` does the same.
- When a test receiver must not show the crash dialog, pass `--exit-after <seconds>`.
- Preserve concurrent work. Report software checks and physical phone results separately. Receiver source is under `app`; the Bluetooth backend lives beside it in `native-ble-prototype`.

## Releases

Releases ship only through the Microsoft Store (3-day free trial from download, then monthly or lifetime access). No ZIP is published from 1.0.0 on.

- Partner Center identity (Product identity page):
  - `Package/Identity/Name`: `GraniteAi.PhonePort`
  - `Package/Identity/Publisher`: `CN=ADD31893-C52D-47EF-A312-6374403B019C`
  - `Package/Properties/PublisherDisplayName`: `GraniteAi`
  - Store ID `9N62X9J9KVT8`; listing `https://apps.microsoft.com/detail/9N62X9J9KVT8`; Store app link `ms-windows-store://pdp/?productid=9N62X9J9KVT8`
  - Product page `https://graniteai.co/PhonePort` (About box, `AIRWINDOWS_HOME_URL`); support page `https://graniteai.co/PhonePort/Support` (Help > PhonePort support, `AIRWINDOWS_SUPPORT_URL`)
- Bump the version: set `project(... VERSION x.y.z)` and `AIRWINDOWS_VERSION_SUFFIX` in `app/CMakeLists.txt`. Run `git grep <old-version>`. Keep text that is about an older release (its notes, its GitHub release links and asset names). Point anything that tells a user how to get the app at the Store listing. Add the version's section to `app/CHANGELOG.md`.
- Build `-Config Release` (`./app/scripts/build.ps1 -Config Release -Target AirWindowsNative` also builds iosctl), run the checks above, then `./app/scripts/package.ps1 -Release -OutDir app\dist\release-<version>` and `python scripts/check-package.py app\dist\release-<version>` for the source and symbols archives.
- Store package, exactly (version `x.y.z.0` comes from the exe):

  ```powershell
  ./app/scripts/package-msix.ps1 -IdentityName GraniteAi.PhonePort -Publisher "CN=ADD31893-C52D-47EF-A312-6374403B019C" -PublisherDisplayName "GraniteAi" -SourceUrl https://github.com/ClariSortAi/phoneport/tree/v<version> -OutDir app\dist\store-<version>
  ```

- Never `-Register` a package with the real identity on a dev PC; the identity belongs to the Store install. Check it by unpacking: `makeappx unpack /p <msix> /d <scratch dir>` and read `AppxManifest.xml`.
- Upload `app\dist\store-<version>\PhonePort-<version>.0-x64.msix` in Partner Center. Before submitting, publish the source at the `-SourceUrl` address (tag `v<version>`): `SOURCE.txt` in the package names it (GPL-3 section 6).

## Kept names (do not rename)

The product is PhonePort everywhere a user reads it. These identifiers keep the old name, AirWindows, on purpose. Renaming any of them breaks a running older receiver, an older frame client, saved settings or a published link. Leave them as they are.

- IPC between receivers and clients (a running receiver of any version must still hand over, and older clients must still connect):
  - window classes `AirWindowsMainWindow`, `AirWindowsVideoWindow`, `AirWindowsGuide`
  - single-instance mutex `Local\AirWindows.Receiver`; window properties `AirWindows.Primary`, `AirWindows.Hot`, `AirWindows.Behind`
  - registered message `AirWindows.SecondLaunch`
  - frame pipe `\\.\pipe\AirWindows.Frames.<pid>` and its protocol fields
  - iosctl input mutex `Local\AirWindows.IosCtl.Input.<pid>`
- From 1.1.0: the notification pipe `\\.\pipe\AirWindows.Notifications.<pid>`, the panel's window class `AirWindowsNotifications`, and the settings keys `ShowNotifications`, `ShareNotifications`, `NotificationApps` and `NotificationsExplained`. The log tag is `[NOTIFY]`.
- Data: unpackaged folder `%LOCALAPPDATA%\AirWindows`, the `[AirWindows]` section and every key name in `settings.ini`, including `AgentWaitSeconds` and `ConnectedLinkShown` from 1.0.5. The packaged first-run copy still reads that folder.
- Process discovery accepts `PhonePort.exe`, `AirWindowsNative.exe` and `AirWindows.exe` (iosctl `Receiver.ProcessNames`, `driver.ps1` `$ReceiverNames`). Keep all three.
- Build names: CMake `project(AirWindows ...)`, targets `AirWindowsNative` (its `OUTPUT_NAME` is `PhonePort`) and `AirWindows` (a twin of the same program that nothing ships), `AIRWINDOWS_*` variables and macros, `AIRWINDOWS-UPSTREAM-COMMIT.txt`, `airwindows_recvfrom`, the Win32 assembly names in `app.manifest` and `iosctl.manifest`.
- Files and modules other tools import or call: `app/scripts/airwindows_frames.py`, `observe-phone.py`, `iosctl`, the skill folder `.claude/skills/run-airwindows`, its work folder `.local/run-airwindows`, the variable `AIRWINDOWS_DRIVER_EXE`.
- MSIX probe names: `GraniteAi.AirWindows.Probe`, `AirWindowsProbe*`. (The receiver's `Application Id` is `PhonePort`; once the Store publishes 1.0.0 it must never change, because it is part of the app's user model ID.)
- The repository is `github.com/ClariSortAi/phoneport` from 1.0.3; GitHub redirects the old address. Keep every `github.com/ClariSortAi/airwindows` URL that text about an older release cites, and every published release asset name, for example `AirWindows-0.3.1-rc.5-win-x64.zip` and the `Start-AirWindows.cmd` and `AirWindowsNative.exe` inside it. New releases are named `PhonePort-<version>-...`.
- Released entries in `app/CHANGELOG.md`, `provenance/`, git history and everything under `airdrop-native/`.
