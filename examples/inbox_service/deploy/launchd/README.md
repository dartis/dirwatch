# macOS (launchd)

Edit the `/Users/YOU/...` paths in `com.example.inbox-service.plist`, then:

```sh
sudo install -m 755 build/examples/inbox_service /usr/local/bin/
cp com.example.inbox-service.plist ~/Library/LaunchAgents/
launchctl bootstrap gui/$(id -u) ~/Library/LaunchAgents/com.example.inbox-service.plist   # load + start
```

| Task | Command |
|---|---|
| Status | `launchctl print gui/$(id -u)/com.example.inbox-service` |
| Logs | `tail -f ~/Library/Logs/inbox-service.log` |
| Rescan inbox | `launchctl kill SIGHUP gui/$(id -u)/com.example.inbox-service` |
| Restart | `launchctl kickstart -k gui/$(id -u)/com.example.inbox-service` |
| Stop + unload | `launchctl bootout gui/$(id -u)/com.example.inbox-service` |

A LaunchAgent starts at login. To start at boot without anyone logged in, install it as a daemon:
copy the plist to `/Library/LaunchDaemons/`, add `<key>UserName</key><string>youruser</string>`,
`sudo chown root:wheel` it, and use `sudo launchctl bootstrap system /Library/LaunchDaemons/...`.

**Privacy permissions:** if the inbox is under `~/Documents`, `~/Desktop`, `~/Downloads` or an
external/network volume, macOS blocks background processes from reading it until you grant access.
Add `/usr/local/bin/inbox_service` under System Settings → Privacy & Security → Full Disk Access.
Symptoms otherwise: "Operation not permitted" errors in the log and no events.
