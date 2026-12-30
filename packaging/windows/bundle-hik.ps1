# Подготовка проверенного 32-битного комплекта для локальной сборки Windows.
param(
    [string]$Source = "${env:ProgramFiles(x86)}\SADP\SADP",
    [string]$Destination = "$PSScriptRoot\..\..\dist\HikSDK32"
)
$ErrorActionPreference = 'Stop'
$files = @{
    'HCNetSDK.dll' = 'F0B78169EF91F1625F04FBB5D47BA71F15B1ECAC725ACAFB78DFD325C5FA9CA0'
    'HCCore.dll' = 'A872FE1878CA041AF09E1A7BD8DAE6A6F741771221638FADBEE89E4840057A54'
    'HCNetSDKCom\HCPlayBack.dll' = 'B40139E98C84992A9593859E0914DC414DC6BE7A8F48B5BFAAA8769D2A665380'
    'HCNetSDKCom\HCCoreDevCfg.dll' = '3DE3AB41AB8F205237E0B5C44CE741AD3EAEAB1D35AD53B925242E7009ABCCAD'
}
foreach ($name in $files.Keys) {
    $file = Join-Path $Source $name
    if ((Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $files[$name]) {
        throw "Unexpected HCNetSDK version: $name"
    }
}
New-Item -ItemType Directory -Force -Path (Join-Path $Destination 'HCNetSDKCom') | Out-Null
foreach ($name in $files.Keys) {
    Copy-Item -LiteralPath (Join-Path $Source $name) -Destination (Join-Path $Destination $name) -Force
}
