param([Parameter(Mandatory=$true)][string]$RuntimeDirectory,[switch]$ProbeOnly)
$ErrorActionPreference='Stop'
$dir=(Resolve-Path -LiteralPath $RuntimeDirectory).Path
$required=@('avcodec-61.dll','avformat-61.dll','avutil-59.dll','swscale-8.dll','swresample-5.dll')
foreach($n in $required){if(!(Test-Path -LiteralPath (Join-Path $dir $n))){throw "Missing $n"}}
$dest=Join-Path $env:LOCALAPPDATA ('DNO.CAM-codecs\external-'+[guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item -Path (Join-Path $PSScriptRoot '*') -Destination $dest -Recurse
foreach($n in $required){Copy-Item -LiteralPath (Join-Path $dir $n) -Destination $dest -Force}
$extVpl=Join-Path $dir 'libvpl.dll'
if(Test-Path $extVpl){Copy-Item $extVpl $dest}
$probe=Join-Path $dest 'codec-test.exe'
$result=& $probe 2>&1 | Out-String
Write-Host $result
if($LASTEXITCODE -ne 0 -or $result -notmatch 'runtime 61 61 59'){throw 'FFmpeg ABI mismatch'}
if($result -notmatch 'rtsp playback_clock=yes'){Write-Warning 'TIANDY RTSP playback_clock patch absent; archive compatibility is not guaranteed.';if(!$ProbeOnly -and (Read-Host 'Proceed? Type YES') -cne 'YES'){exit 0}}
if(!$ProbeOnly){Start-Process -FilePath (Join-Path $dest 'DNO.CAM Viewer.exe') -WorkingDirectory $dest}
