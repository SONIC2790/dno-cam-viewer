# Комплект NetSDK, проверенный с Dahua DH-XVR5216AN-I2.
param(
    [string]$Source = "${env:ProgramFiles(x86)}\Smart Professional Surveillance System\SmartPSS",
    [string]$Destination = "$PSScriptRoot\..\..\dist\DahuaSDK32"
)
$ErrorActionPreference = 'Stop'
$file = Join-Path $Source 'dhnetsdk.dll'
$expected = '102358FDE12E615CA408BA17DEC96DD668150CD44CD3C047DEFFBA859E3890A8'
if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $expected) {
    throw 'Unexpected Dahua NetSDK version'
}
New-Item -ItemType Directory -Force -Path $Destination | Out-Null
Copy-Item -LiteralPath $file -Destination (Join-Path $Destination 'dhnetsdk.dll') -Force
