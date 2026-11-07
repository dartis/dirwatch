# Windows (Service Control Manager)

`inbox_service.exe --service ...` runs under the Service Control Manager: it reports
start-pending/running/stopped, stops gracefully on Stop or system shutdown, and rescans the inbox on
the `paramchange` control. Without `--service` it runs as a console program (Ctrl-C to stop).

Install from an elevated PowerShell:

```powershell
.\install-service.ps1 -Exe C:\Tools\inbox_service.exe -Inbox D:\Inbox
```

This registers an automatic (delayed) start service named `InboxService` that restarts on failure,
and starts it. Options: `-Processed`, `-Failed`, `-LogFile` (default
`%ProgramData%\InboxService\inbox_service.log`), `-Name`, `-Credential`, `-Poll`.

| Task | Command |
|---|---|
| Status | `Get-Service InboxService` |
| Logs | `Get-Content $env:ProgramData\InboxService\inbox_service.log -Wait` |
| Rescan inbox | `sc.exe control InboxService paramchange` |
| Restart | `Restart-Service InboxService` |
| Remove | `.\uninstall-service.ps1` |

**Runtime DLLs:** services don't see your user `PATH`. Build with MSVC and either install the
Visual C++ Redistributable or link the runtime statically (`-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded`).
For MinGW builds, copy `libstdc++-6.dll`, `libgcc_s_seh-1.dll` and `libwinpthread-1.dll` next to the exe.

**Network shares:** the default LocalSystem account reaches shares only as the computer account,
and mapped drive letters don't exist for services. Use the UNC path, `-Credential` with an account
that has access, and `-Poll` (SMB change notifications miss changes made by other machines).
