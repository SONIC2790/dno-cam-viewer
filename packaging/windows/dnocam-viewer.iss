; Установщик DNO.CAM Viewer для Windows (Inno Setup 6).
; Сборка: packaging\windows\build-installer.bat  (сначала build-win.bat — нужна готовая папка dist\)
; Результат: dist-installer\DNO.CAM-Viewer-Setup-<версия>.exe
;
; Тихая установка:   Setup.exe /VERYSILENT /SUPPRESSMSGBOXES
; Тихое удаление:    "C:\Program Files\DNO.CAM Viewer\unins000.exe" /VERYSILENT          (настройки остаются)
;                    ... /VERYSILENT /PURGE                                              (вместе с настройками)

#define Root "..\.."
#define AppName "DNO.CAM Viewer"
#define AppExe "DNO.CAM Viewer.exe"
#define AppVerFull GetVersionNumbersString(Root + "\dist\" + AppExe)
; 0.1.0.0 -> 0.1.0
#define AppVersion Copy(AppVerFull, 1, RPos(".", AppVerFull) - 1)

[Setup]
; Постоянный идентификатор программы — не менять, иначе обновление встанет второй копией
AppId={{6C2B9F4E-3D1A-4B7E-9A55-0D1C8E7F2A63}
AppName={#AppName}
AppVersion={#AppVersion}
AppVerName={#AppName} {#AppVersion}
AppPublisher=DNO-iT
AppPublisherURL=https://dno-it.ru
AppSupportURL=https://dno-it.ru
AppCopyright=(c) DNO-iT
VersionInfoVersion={#AppVerFull}
VersionInfoCompany=DNO-iT
VersionInfoDescription=Установка {#AppName}
DefaultDirName={autopf}\{#AppName}
DefaultGroupName={#AppName}
DisableProgramGroupPage=yes
UninstallDisplayName={#AppName}
UninstallDisplayIcon={app}\{#AppExe}
; 64-битная программа: Program Files (не x86)
ArchitecturesAllowed=x64compatible
ArchitecturesInstallIn64BitMode=x64compatible
MinVersion=10.0
PrivilegesRequired=admin
; /CURRENTUSER в командной строке — установка без прав администратора (в профиль пользователя)
PrivilegesRequiredOverridesAllowed=commandline
; Закрыть запущенную программу перед обновлением/удалением
CloseApplications=yes
; Ассоциация файлов .dnocam (перенос дерева устройств) — обновить значки в проводнике
ChangesAssociations=yes
RestartApplications=no
SetupIconFile={#Root}\resources\app.ico
WizardStyle=modern
WizardImageFile=wizard_100.bmp,wizard_125.bmp,wizard_150.bmp,wizard_175.bmp,wizard_200.bmp
WizardSmallImageFile=small_100.bmp,small_125.bmp,small_150.bmp,small_175.bmp,small_200.bmp
WizardImageStretch=no
WizardImageBackColor=clWhite
OutputDir={#Root}\dist-installer
#ifdef HikBundle
OutputBaseFilename=DNO.CAM-Viewer-Setup-{#AppVersion}-All-in-One
#else
OutputBaseFilename=DNO.CAM-Viewer-Setup-{#AppVersion}
#endif
Compression=lzma2/ultra64
SolidCompression=yes
LZMANumBlockThreads=4

[Languages]
Name: "russian"; MessagesFile: "compiler:Languages\Russian.isl"
Name: "english"; MessagesFile: "compiler:Default.isl"

[CustomMessages]
russian.TypeFull=Полная — просмотр, архив, PTZ, ручная запись и сервер записи (запись по расписанию и движению)
russian.TypeViewer=Клиент — подключение к серверу и камерам, без местной службы записи
russian.CompMain=DNO.CAM Viewer — просмотр, архив, PTZ, сервер DNO.CAM
russian.CompRecorder=Сервер записи — служба: пишет камеры по расписанию и движению, даже когда программа закрыта
english.TypeFull=Full — viewing, archive, PTZ, manual recording and recording server
english.TypeViewer=Client — connect to servers and cameras, no local recording service
english.CompMain=DNO.CAM Viewer — viewing, archive, PTZ, DNO.CAM server
english.CompRecorder=Recording server — Windows service: scheduled and motion recording
russian.UninstallProgram=Удалить %1
russian.PurgeAsk=Удалить также настройки программы?%n%nСписок устройств, группы, виды, пароли устройств (зашифрованные), пользователи программы, задания и журнал службы записи.%n%nВидеозаписи (папки «Видео», «DNO.CAM Records» на дисках записи) и снимки не удаляются.
english.PurgeAsk=Also delete program settings?%n%nDevices, groups, views, encrypted device passwords, program users, recorder tasks and log.%n%nRecordings and snapshots are kept.

[Types]
Name: "full"; Description: "{cm:TypeFull}"
Name: "viewer"; Description: "{cm:TypeViewer}"

[Components]
Name: "main"; Description: "{cm:CompMain}"; Types: full viewer; Flags: fixed
; Сервер записи — служба Windows: только при установке для всех пользователей (права администратора)
Name: "recorder"; Description: "{cm:CompRecorder}"; Types: full; Check: IsAdminInstallMode

[Tasks]
Name: "desktopicon"; Description: "{cm:CreateDesktopIcon}"; GroupDescription: "{cm:AdditionalIcons}"

[Files]
Source: "{#Root}\dist\*"; DestDir: "{app}"; Excludes: "dnocam-recorder.exe,HikSDK32\*,HikSDK64\*,DahuaSDK32\*"; Components: main; Flags: ignoreversion recursesubdirs createallsubdirs
#ifdef DahuaBundle
Source: "{#Root}\dist\DahuaSDK32\dhnetsdk.dll"; DestDir: "{app}\DahuaSDK32"; Components: main; Flags: ignoreversion
#endif
#ifdef HikBundle
Source: "{#Root}\dist\HikSDK32\HCNetSDK.dll"; DestDir: "{app}\HikSDK32"; Components: main; Flags: ignoreversion
Source: "{#Root}\dist\HikSDK32\HCCore.dll"; DestDir: "{app}\HikSDK32"; Components: main; Flags: ignoreversion
Source: "{#Root}\dist\HikSDK32\HCNetSDKCom\HCPlayBack.dll"; DestDir: "{app}\HikSDK32\HCNetSDKCom"; Components: main; Flags: ignoreversion
Source: "{#Root}\dist\HikSDK32\HCNetSDKCom\HCCoreDevCfg.dll"; DestDir: "{app}\HikSDK32\HCNetSDKCom"; Components: main; Flags: ignoreversion
#endif
Source: "{#Root}\dist\dnocam-recorder.exe"; DestDir: "{app}"; Components: recorder; Flags: ignoreversion

[Icons]
Name: "{group}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"
Name: "{group}\{cm:UninstallProgram,{#AppName}}"; Filename: "{uninstallexe}"
Name: "{autodesktop}\{#AppName}"; Filename: "{app}\{#AppExe}"; WorkingDir: "{app}"; Tasks: desktopicon

[Run]
; Служба записи (сервер видеозаписи): установка / обновление и запуск. Только при установке для всех пользователей.
Filename: "{app}\dnocam-recorder.exe"; Parameters: "--install"; StatusMsg: "Установка службы записи…"; Flags: runhidden waituntilterminated; Components: recorder
Filename: "{app}\{#AppExe}"; Description: "{cm:LaunchProgram,{#AppName}}"; WorkingDir: "{app}"; Flags: nowait postinstall skipifsilent

[UninstallRun]
Filename: "{app}\dnocam-recorder.exe"; Parameters: "--uninstall"; Flags: runhidden waituntilterminated; RunOnceId: "RemoveRecorder"

[INI]
Filename: "{app}\installation.ini"; Section: "setup"; Key: "client"; String: "1"; Components: not recorder
Filename: "{app}\installation.ini"; Section: "setup"; Key: "client"; String: "0"; Components: recorder

[Registry]
; Автозапуск включается в настройках программы; при удалении программы — убрать
Root: HKCU; Subkey: "Software\Microsoft\Windows\CurrentVersion\Run"; ValueType: none; ValueName: "DNO.CAM Viewer"; Flags: uninsdeletevalue dontcreatekey

; Файлы переноса дерева .dnocam открываются в программе (HKA: HKLM при обычной установке, HKCU при /CURRENTUSER)
Root: HKA; Subkey: "Software\Classes\.dnocam"; ValueType: string; ValueName: ""; ValueData: "DNOCAMViewer.tree"; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\.dnocam"; ValueType: string; ValueName: "Content Type"; ValueData: "application/json"; Flags: uninsdeletevalue
Root: HKA; Subkey: "Software\Classes\DNOCAMViewer.tree"; ValueType: string; ValueName: ""; ValueData: "Дерево устройств DNO.CAM"; Flags: uninsdeletekey
Root: HKA; Subkey: "Software\Classes\DNOCAMViewer.tree\DefaultIcon"; ValueType: string; ValueName: ""; ValueData: "{app}\{#AppExe},0"
Root: HKA; Subkey: "Software\Classes\DNOCAMViewer.tree\shell\open\command"; ValueType: string; ValueName: ""; ValueData: """{app}\{#AppExe}"" ""%1"""

[UninstallDelete]
Type: files; Name: "{app}\installation.ini"
; Всё, что могло появиться в папке программы после установки
Type: filesandordirs; Name: "{app}"

[Code]
const
  XiaomiFirewallRule = 'DNO.CAM Xiaomi LAN UDP';

procedure UpdateXiaomiFirewall(const InstallRule: Boolean);
var
  Code: Integer;
  Bridge, Netsh, Rule: String;
begin
  if not IsAdminInstallMode then
    Exit;
  Bridge := ExpandConstant('{app}\go2rtc\go2rtc_windows_amd64.exe');
  Netsh := ExpandConstant('{sys}\netsh.exe');
  Rule := ' name="' + XiaomiFirewallRule + '" dir=in program="' + Bridge + '"';
  Exec(Netsh, 'advfirewall firewall delete rule' + Rule, '', SW_HIDE, ewWaitUntilTerminated, Code);
  if InstallRule and FileExists(Bridge) then
  begin
    if not Exec(Netsh, 'advfirewall firewall add rule' + Rule +
      ' action=allow protocol=UDP profile=private remoteip=localsubnet enable=yes',
      '', SW_HIDE, ewWaitUntilTerminated, Code) then
      Log('Не удалось запустить настройку правила входящего UDP для Xiaomi.')
    else if Code <> 0 then
      Log('Не удалось настроить правило входящего UDP для Xiaomi, код ' + IntToStr(Code) + '.');
  end;
end;

function CmdLineHasParam(const Name: String): Boolean;
var
  I: Integer;
begin
  Result := False;
  for I := 1 to ParamCount do
    if CompareText(ParamStr(I), Name) = 0 then
      Result := True;
end;

procedure CurUninstallStepChanged(CurUninstallStep: TUninstallStep);
var
  Purge: Boolean;
begin
  if CurUninstallStep = usUninstall then
    UpdateXiaomiFirewall(False);
  if CurUninstallStep <> usPostUninstall then
    Exit;
  // Настройки: %LOCALAPPDATA%\CamViewer (camviewer.json, secret.key)
  if UninstallSilent then
    Purge := CmdLineHasParam('/PURGE')
  else
    Purge := MsgBox(CustomMessage('PurgeAsk'), mbConfirmation, MB_YESNO or MB_DEFBUTTON1) = IDYES;
  if Purge then
  begin
    DelTree(ExpandConstant('{localappdata}\CamViewer'), True, True, True);
    // Служба записи: настройки, ключ, журнал, события (записи на дисках остаются)
    DelTree(ExpandConstant('{commonappdata}\DNO.CAM Viewer\Recorder'), True, True, True);
  end;
end;

// Переустановка вариантом «Просмотр» поверх «Полной»: служба и её файл больше не нужны
procedure CurStepChanged(CurStep: TSetupStep);
var
  Code: Integer;
  Exe: String;
begin
  if CurStep <> ssPostInstall then
    Exit;
  UpdateXiaomiFirewall(True);
  Exe := ExpandConstant('{app}\dnocam-recorder.exe');
  if IsAdminInstallMode and not WizardIsComponentSelected('recorder') and FileExists(Exe) then
  begin
    Exec(Exe, '--uninstall', '', SW_HIDE, ewWaitUntilTerminated, Code);
    DeleteFile(Exe);
  end;
end;

// Обновление: остановить службу записи, иначе её файл занят (она сама дописывает файлы)
function PrepareToInstall(var NeedsRestart: Boolean): String;
var
  Code: Integer;
  Exe: String;
begin
  Result := '';
  Exe := ExpandConstant('{app}\dnocam-recorder.exe');
  if IsAdminInstallMode and FileExists(Exe) then
    Exec(Exe, '--stop', '', SW_HIDE, ewWaitUntilTerminated, Code);
end;
