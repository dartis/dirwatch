#Requires -RunAsAdministrator
<#
.SYNOPSIS
    Stops and removes the inbox service. Files in the inbox, processed and failed folders are kept.
#>
param([string] $Name = 'InboxService')
$ErrorActionPreference = 'Stop'

$svc = Get-Service $Name -ErrorAction SilentlyContinue
if (-not $svc) { Write-Host "Service '$Name' is not installed."; return }
if ($svc.Status -ne 'Stopped') {
    Stop-Service $Name                          # graceful: finishes the file in progress
    $svc.WaitForStatus('Stopped', '00:01:00')
}
sc.exe delete $Name | Out-Null
Write-Host "Removed service '$Name'."
