#define SDK_NAME L"\\HCNetSDK.dll"
#define OUTPUT_NAME "\\source.mp4"
#include "DownloadWorker.h"

typedef struct {
    BYTE serial[48], alarmIn, alarmOut, disks, type, analog, firstAnalog, audio, digital;
    BYTE flags[10], firstDigital, firstTalk, digitalHigh, reserved[187];
} DeviceInfoV30;

static int errorCode(DWORD code)
{
    // Неверный пароль, недостаточно прав или блокировка. Не повторять авторизацию.
    return code == 1 || code == 2 || code == 153 || code == 154 ? 11 : 10;
}

#define PROC(type, name, args) type (WINAPI *name) args = (type (WINAPI *) args)GetProcAddress(lib, "NET_DVR_" #name)
#define REQUIRED(type, name, args) PROC(type, name, args); if (!name) return 10

static int download(HMODULE lib)
{
    REQUIRED(BOOL, Init, (void));
    REQUIRED(BOOL, Cleanup, (void));
    REQUIRED(DWORD, GetLastError, (void));
    REQUIRED(BOOL, SetConnectTime, (DWORD, DWORD));
    REQUIRED(LONG, Login_V30, (char *, WORD, char *, char *, DeviceInfoV30 *));
    REQUIRED(BOOL, Logout, (LONG));
    REQUIRED(LONG, GetFileByTime, (LONG, LONG, DeviceTime *, DeviceTime *, char *));
    REQUIRED(BOOL, PlayBackControl, (LONG, DWORD, DWORD, DWORD *));
    REQUIRED(LONG, GetDownloadPos, (LONG));
    REQUIRED(BOOL, StopGetFile, (LONG));
    PROC(BOOL, GetSDKLocalCfg, (int, void *));
    PROC(BOOL, SetSDKLocalCfg, (int, void *));

    if (!readRequest()) return 10;
    if (stopped() || !Init()) return 10;
    int result = 10;
    LONG id = -1, handle = -1;
    DeviceInfoV30 info = {0};
    BYTE cfg[256] = {0};
    SetConnectTime(4000, 1);
    if (GetSDKLocalCfg && SetSDKLocalCfg && GetSDKLocalCfg(17, cfg)) {
        cfg[1] = 1; // NET_DVR_LOCAL_GENERAL_CFG.byNotSplitRecordFile
        SetSDKLocalCfg(17, cfg);
    }
    id = Login_V30(host, (WORD)port, user, password, &info);
    SecureZeroMemory(password, sizeof(password));
    if (id < 0) { result = errorCode(GetLastError()); goto done; }
    sendLine("LOGIN\n");
    if (stopped()) goto done;
    int number;
    if (channel <= info.analog)
        number = (info.firstAnalog ? info.firstAnalog : 1) + channel - 1;
    else if (channel <= info.analog + info.digital + 256 * info.digitalHigh && info.firstDigital)
        number = info.firstDigital + channel - info.analog - 1;
    else goto done;
    handle = GetFileByTime(id, number, &from, &to, path);
    if (handle < 0 || !PlayBackControl(handle, 1, 0, NULL)) {
        result = errorCode(GetLastError());
        goto done;
    }
    // Оставляем скорость передачи на усмотрение регистратора.
    while (!stopped()) {
        LONG pos = GetDownloadPos(handle);
        if (pos < 0 || pos > 100) { result = errorCode(GetLastError()); break; }
        char line[9] = "POS 000\n";
        line[4] += pos / 100;
        line[5] += pos / 10 % 10;
        line[6] += pos % 10;
        sendLine(line);
        if (pos == 100) { result = 0; break; }
        Sleep(200);
    }
done:
    if (handle >= 0) StopGetFile(handle);
    if (id >= 0) Logout(id);
    Cleanup();
    return result;
}

