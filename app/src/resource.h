#pragma once

// Explorer shows the icon with the lowest id.
#define IDI_APP 100
#define IDD_RENAME 101
#define IDC_NAME_EDIT 1001

// Menu commands
#define IDM_RENAME 40001
#define IDM_RESTART 40002
#define IDM_OPEN_LOG_FOLDER 40003
#define IDM_EXIT 40004
// Receiver > Show iPhone notifications (reader and store), Let agents read notifications… (the
// local pipe; greyed unless the first is on), and Notification apps > All apps.
#define IDM_SHOW_NOTIFICATIONS 40005
#define IDM_SHARE_NOTIFICATIONS 40006
#define IDM_NOTIFICATION_APPS 40007
// Receiver > Notification apps: one id per app listed, in the order SyncMenu lists them.
#define IDM_NOTIFICATION_APP_FIRST 40200
#define IDM_NOTIFICATION_APP_COUNT 64
#define IDM_FPS_30 40010
#define IDM_FPS_60 40011
#define IDM_DECODER_AUTO 40020
#define IDM_DECODER_HARDWARE 40021
#define IDM_DECODER_SOFTWARE 40022
#define IDM_VSYNC 40030
#define IDM_ALLOW_H265 40031
#define IDM_FULLSCREEN 40040
#define IDM_FIT_WINDOW 40041
#define IDM_ALWAYS_ON_TOP 40042
#define IDM_SHOW_STATUS 40043
// View > Mute iPhone sound: silences the PC's speakers only. Recordings keep the sound.
#define IDM_MUTE_SOUND 40044
// View > Notifications panel: shows or hides the list of iPhone notifications beside the picture.
// Greyed unless Show iPhone notifications is on.
#define IDM_NOTIFICATIONS_PANEL 40045
#define IDM_ABOUT 40051
#define IDM_SETUP_GUIDE 40052
// Microsoft Store installs in trial (and --selftest-license): Help menu and the unlock panel's button.
#define IDM_BUY_APP 40053
// Help > PhonePort support: opens the support page (AIRWINDOWS_SUPPORT_URL, help step help-menu) in the browser.
#define IDM_SUPPORT 40054
// Help > Rate PhonePort…: copies from the Store (and --selftest-license), bought or in trial.
#define IDM_RATE_APP 40055
#define IDM_MANAGE_MONTHLY 40056
#define IDM_SCREENSHOT 40060
#define IDM_RECORD 40061
#define IDM_OPEN_SCREENSHOTS 40062
#define IDM_OPEN_RECORDINGS 40063
// Receiver > Agent wait after my input: one id per entry of kAgentWaits (main.cpp), in order.
#define IDM_AGENT_WAIT_FIRST 40070
// One id per entry of VideoQualities(), in order.
#define IDM_QUALITY_FIRST 40100
