#Requires -RunAsAdministrator
<#
.SYNOPSIS
    Installs inbox_service.exe as a Windows service that starts automatically at boot.

.EXAMPLE
    .\install-service.ps1 -Exe C:\Tools\inbox_service.exe -Inbox D:\Inbox

.EXAMPLE
    # Inbox on a file share: use the UNC path, an account that can reach the share, and polling.
    .\install-service.ps1 -Exe C:\Tools\inbox_service.exe -Inbox \\fileserver\drop -Poll `
        -Credential (Get-Credential CORP\svc-inbox)
#>
param(
    [Parameter(Mandatory)] [string] $Exe,
    [Parameter(Mandatory)] [string] $Inbox,
    [string] $Processed,
    [string] $Failed,
    [string] $LogFile = (Join-Path $env:ProgramData 'InboxService\inbox_service.log'),
    [string] $Name = 'InboxService',
    [pscredential] $Credential,   # default: LocalSystem
    [switch] $Poll                # for network shares written to by other machines
)
$ErrorActionPreference = 'Stop'

function Normalize([string] $p) {
    if (-not [IO.Path]::IsPathRooted($p)) { throw "Use an absolute path (services start in System32): $p" }
    # A trailing backslash before a closing quote would escape the quote on the command line.
    if ($p.Length -gt 3) { $p = $p.TrimEnd('\') }
    return $p
}

$Exe = (Resolve-Path $Exe).Path
$Inbox = Normalize $Inbox
$Processed = Normalize ($(if ($Processed) { $Processed } else { Join-Path $Inbox 'processed' }))
$Failed = Normalize ($(if ($Failed) { $Failed } else { Join-Path $Inbox 'failed' }))
$LogFile = Normalize $LogFile

if ($Inbox -match '^([A-Za-z]):') {
    $drive = Get-PSDrive $Matches[1] -ErrorAction SilentlyContinue
    if ($drive -and $drive.DisplayRoot) {
        Write-Warning "$($Matches[1]): is a mapped network drive, which services cannot see. Use the UNC path: $($drive.DisplayRoot)"
    }
}
if (Get-Service $Name -ErrorAction SilentlyContinue) {
    throw "Service '$Name' already exists. Run .\uninstall-service.ps1 -Name $Name first."
}

$argList = @('--service',
             '--inbox', "`"$Inbox`"",
             '--processed', "`"$Processed`"",
             '--failed', "`"$Failed`"",
             '--log', "`"$LogFile`"")
if ($Poll) { $argList += '--poll' }
$binPath = "`"$Exe`" " + ($argList -join ' ')

$params = @{
    Name           = $Name
    BinaryPathName = $binPath
    DisplayName    = 'dirwatch inbox service'
    Description    = "Processes files dropped into $Inbox"
    StartupType    = 'Automatic'
}
if ($Credential) { $params.Credential = $Credential }
New-Service @params | Out-Null

# Start a little after boot (network and shares available), restart on failure
# (5 s, 5 s, then every 30 s; failure count resets after a day), and treat a stop with a
# non-zero exit code as a failure too.
sc.exe config $Name start= delayed-auto | Out-Null
sc.exe failure $Name reset= 86400 actions= restart/5000/restart/5000/restart/30000 | Out-Null
sc.exe failureflag $Name 1 | Out-Null

Start-Service $Name
Get-Service $Name | Format-Table Name, Status, StartType -AutoSize
Write-Host "Log: $LogFile"
