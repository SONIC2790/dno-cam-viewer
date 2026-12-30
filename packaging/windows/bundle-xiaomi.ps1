param([string]$GoExe = 'go.exe')

$ErrorActionPreference = 'Stop'
$version = 'v1.11.0'
$module = "github.com/AlexxIT/go2rtc@$version"
$checksum = 'h1:+TqrNfAqvSCFQQSNlKMmyqOJhjdQfKo4d1kYOg+6dvk='
$root = (Resolve-Path (Join-Path $PSScriptRoot '..\..')).Path
$destination = Join-Path $root 'dist\go2rtc'
$temporary = Join-Path ([System.IO.Path]::GetTempPath()) "dnocam-go2rtc-$([Guid]::NewGuid().ToString('N'))"
New-Item -ItemType Directory -Force -Path $destination | Out-Null
$downloadText = & $GoExe mod download -json $module
if ($LASTEXITCODE -ne 0) { throw 'Unable to download go2rtc source' }
$download = ($downloadText -join "`n") | ConvertFrom-Json
if ($download.Sum -cne $checksum) { throw 'go2rtc module checksum mismatch' }
Copy-Item -LiteralPath $download.Dir -Destination $temporary -Recurse
Get-ChildItem -LiteralPath $temporary -Recurse -File | ForEach-Object { $_.IsReadOnly = $false }
Push-Location -LiteralPath $temporary
try {
    & git.exe apply (Join-Path $PSScriptRoot 'go2rtc-cloud.patch')
    if ($LASTEXITCODE -ne 0) { throw 'Unable to apply the go2rtc relay patch' }
    $env:CGO_ENABLED = '0'
    $env:GOOS = 'windows'
    $env:GOARCH = 'amd64'
    & $GoExe build -trimpath -o (Join-Path $destination 'go2rtc_windows_amd64.exe') .
    if ($LASTEXITCODE -ne 0) { throw 'Unable to build go2rtc' }
    Copy-Item -LiteralPath (Join-Path $temporary 'LICENSE') -Destination $destination -Force
} finally {
    Pop-Location
}
