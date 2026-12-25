# Runs the offline JS + native suites with live console and a transcript log.
# Called from test.bat; streams stay separate so colors pass through and
# PowerShell never wraps stderr lines in NativeCommandError records.
param(
  [string]$LogPath = ""
)

$ErrorActionPreference = "Continue"

$projectRoot = Split-Path $PSScriptRoot -Parent
if ([string]::IsNullOrEmpty($LogPath)) {
  $LogPath = Join-Path $projectRoot "last-test.log"
}

# Transcript appends when the file already exists; start clean instead.
if (Test-Path $LogPath) { Remove-Item $LogPath -Force }

try { Stop-Transcript | Out-Null } catch { }

try {
  Start-Transcript -Path $LogPath -Force | Out-Null
} catch {
  Write-Host "WARNING: could not start transcript: $_"
}

Set-Location $projectRoot
& node "$projectRoot\scripts\test.cjs"
$rc = $LASTEXITCODE
if ($null -eq $rc) { $rc = 1 }

try { Stop-Transcript | Out-Null } catch { }

exit $rc
