# Running inbox_service at startup

| Platform | Mechanism | Files |
|---|---|---|
| Linux | systemd unit | [`systemd/`](systemd/README.md) |
| macOS | launchd agent or daemon | [`launchd/`](launchd/README.md) |
| Windows | Windows service | [`windows/`](windows/README.md) |

All three restart the service if it crashes, stop it gracefully (the file in progress is finished;
queued files stay in the inbox and are picked up by the start-up scan next time), and send its log
somewhere persistent. Always use absolute paths: services don't start in your working directory.
