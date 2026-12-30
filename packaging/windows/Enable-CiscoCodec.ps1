param([switch]$Disable)
$ErrorActionPreference='Stop'
$root=Join-Path $env:LOCALAPPDATA 'DNO.CAM-codecs\Cisco'
if($Disable){$flag=Join-Path $root 'enabled';if(Test-Path -LiteralPath $flag){Remove-Item -LiteralPath $flag};Write-Host 'Cisco module disabled.';exit 0}
Get-Content (Join-Path $PSScriptRoot 'licenses\Cisco-OpenH264-BINARY_LICENSE.txt')
Write-Host 'OpenH264 Video Codec provided by Cisco Systems, Inc.'
if((Read-Host 'Download the module directly from Cisco and enable it? Type YES') -cne 'YES'){exit 0}
$zip='C:\Program Files\7-Zip\7z.exe'
if(!(Test-Path -LiteralPath $zip)){throw '7-Zip is required to unpack the official .bz2 download.'}
New-Item -ItemType Directory -Force $root | Out-Null
$b=Join-Path $root 'openh264-2.7.0-win64.dll.bz2'
$d=Join-Path $root 'openh264-2.7.0-win64.dll'
Invoke-WebRequest -UseBasicParsing -Uri 'https://ciscobinary.openh264.org/openh264-2.7.0-win64.dll.bz2' -OutFile $b
if((Get-FileHash $b -Algorithm SHA256).Hash -ne '7073fda55e904ac515f787d9728c4bcf9965ec7c91c9f84eae3f260ef9b9b37c'){throw 'Compressed Cisco artifact SHA256 mismatch'}
& $zip x -y "-o$root" $b | Out-Null
if($LASTEXITCODE -ne 0){throw 'Extraction failed'}
if((Get-FileHash $d -Algorithm SHA256).Hash -ne '0ef5e7f3b38753b15c13afa0418d4d7805fa228e6adfd3e425bbf758cff1c288' -or (Get-Item $d).Length -ne 975352){throw 'Cisco module SHA256/size mismatch'}
$sig=Get-AuthenticodeSignature $d
if($sig.Status -notin @('Valid','NotSigned')){throw "Unexpected signature status: $($sig.Status)"}
if($sig.Status -eq 'Valid' -and $sig.SignerCertificate.Subject -notmatch 'Cisco'){throw 'Unexpected signer'}
Write-Host "Cisco binary exact pinned SHA256 verified; signature: $($sig.Status)"
Set-Content -LiteralPath (Join-Path $root 'enabled') -Value 'true' -Encoding ascii
Write-Host 'Restart DNO.CAM. OpenH264 Video Codec provided by Cisco Systems, Inc.'
