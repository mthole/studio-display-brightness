# Hardware acceptance

Use a dedicated test machine. Record each run separately, including any reboot
needed to finish removal. Leave untested results blank.

| Scenario | Acceptance criterion | OS build | Driver version | Relay commit | Result |
|---|---|---|---|---|---|
| Cold boot | Relay starts at login and connects after enumeration | | | | |
| Login before Thunderbolt settles | Automatic connection without intervention | | | | |
| Three sleep/resume cycles | Correct physical brightness and responsive sliders | | | | |
| Display unplug/replug | Automatic recovery | | | | |
| Switch to Mac and back | Brightness reconciles correctly | | | | |
| Explorer restart | Tray icon returns | | | | |
| Tray Restart x25 | Exactly one functioning relay | | | | |
| SSH status and stop | Correct cross-session operation | | | | |
| MX Keys rapid reversals | No lost final levels | | | | |
| Failed relay upgrade | Previous executable restored | | | | |
| Driver uninstall | Verified clean removal | | | | |
